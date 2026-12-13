/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "bench_image.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define BENCH_TRANSFER_MAX UINT64_C(1048576)
#define RESERVE_SENTINEL 0xa5

_Static_assert(sizeof(off_t) >= 8, "benchmark requires 64-bit file offsets");

static int sync_file(int fd)
{
    int rc;
    do {
        rc = fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static int transfer_file(int fd, bool write, uint64_t offset, void *buffer,
                         uint64_t length, uint64_t *completed)
{
    unsigned char *bytes = buffer;
    *completed = 0;
    while (*completed < length) {
        size_t count = (size_t)(length - *completed);
        ssize_t n = write ? pwrite(fd, bytes + (size_t)*completed, count,
                                   (off_t)(offset + *completed)) :
                            pread(fd, bytes + (size_t)*completed, count,
                                  (off_t)(offset + *completed));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            return -1;
        }
        *completed += (uint64_t)n;
    }
    return 0;
}

static int check_file(int fd, struct stat *st)
{
    if (fstat(fd, st) < 0)
        return -1;
    if (!S_ISREG(st->st_mode) || st->st_nlink != 1 || st->st_size < 0) {
        errno = EINVAL;
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0)
        return -1;
    return 0;
}

static bool valid_size(uint64_t bytes)
{
    return bytes >= LS_MEMBER_RESERVE_BYTES + 8 * LS_BLOCK_BYTES &&
           bytes <= INT64_MAX && bytes % (4 * LS_BLOCK_BYTES) == 0;
}

static int random_identity(uint8_t member[LS_IDENTITY_BYTES])
{
    size_t done = 0;
    while (done < LS_IDENTITY_BYTES) {
        ssize_t n = getrandom(member + done, LS_IDENTITY_BYTES - done, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

int bench_image_create(struct bench_image *image, const char *path,
                       uint64_t bytes, struct bench_identity *identity)
{
    struct stat st;
    uint8_t sentinel[4096];
    uint64_t completed;
    int fd, allocation_rc, saved_errno;

    if (image == NULL || path == NULL || identity == NULL ||
        !valid_size(bytes)) {
        errno = EINVAL;
        return -1;
    }
    if (image->opened) {
        errno = EBUSY;
        return -1;
    }
    fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (check_file(fd, &st) < 0)
        goto fail;
    do {
        allocation_rc = posix_fallocate(fd, 0, (off_t)bytes);
    } while (allocation_rc == EINTR);
    if (allocation_rc != 0) {
        errno = allocation_rc;
        goto fail;
    }
    memset(sentinel, RESERVE_SENTINEL, sizeof(sentinel));
    for (uint64_t offset = 0; offset < LS_MEMBER_RESERVE_BYTES;
         offset += sizeof(sentinel)) {
        if (transfer_file(fd, true, offset, sentinel, sizeof(sentinel),
                          &completed) < 0)
            goto fail;
    }
    if (sync_file(fd) < 0 || fstat(fd, &st) < 0)
        goto fail;
    memset(identity, 0, sizeof(*identity));
    identity->device = (uint64_t)st.st_dev;
    identity->inode = (uint64_t)st.st_ino;
    identity->bytes = (uint64_t)st.st_size;
    if (identity->bytes != bytes) {
        errno = ESTALE;
        goto fail;
    }
    if (random_identity(identity->member) < 0)
        goto fail;
    memset(image, 0, sizeof(*image));
    image->fd = fd;
    image->opened = true;
    image->identity = *identity;
    return 0;

fail:
    saved_errno = errno;
    (void)close(fd);
    errno = saved_errno;
    return -1;
}

int bench_image_open(struct bench_image *image, const char *path,
                     const struct bench_identity *identity)
{
    struct stat st;
    int fd, saved_errno;

    if (image == NULL || path == NULL || identity == NULL ||
        !valid_size(identity->bytes)) {
        errno = EINVAL;
        return -1;
    }
    if (image->opened) {
        errno = EBUSY;
        return -1;
    }
    if (lstat(path, &st) < 0)
        return -1;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) {
        errno = EINVAL;
        return -1;
    }
    fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return -1;
    if (check_file(fd, &st) < 0)
        goto fail;
    if ((uint64_t)st.st_dev != identity->device ||
        (uint64_t)st.st_ino != identity->inode ||
        (uint64_t)st.st_size != identity->bytes) {
        errno = ESTALE;
        goto fail;
    }
    memset(image, 0, sizeof(*image));
    image->fd = fd;
    image->opened = true;
    image->identity = *identity;
    return 0;

fail:
    saved_errno = errno;
    (void)close(fd);
    errno = saved_errno;
    return -1;
}

static enum ls_status submit(void *context, enum ls_operation operation,
                             uint64_t offset, uint64_t length, void *buffer,
                             ls_backend_completion completion,
                             void *completion_context)
{
    struct bench_image *image = context;
    if (!image->opened)
        return LS_ERR_CLOSED;
    if (image->pending)
        return LS_ERR_BUSY;
    if ((operation != LS_READ && operation != LS_WRITE && operation != LS_FLUSH) ||
        completion == NULL || length == 0 || offset < LS_MEMBER_RESERVE_BYTES ||
        offset > image->identity.bytes || length > image->identity.bytes - offset ||
        offset % LS_BLOCK_BYTES != 0 || length % LS_BLOCK_BYTES != 0 ||
        (operation != LS_FLUSH && (buffer == NULL || length > BENCH_TRANSFER_MAX)) ||
        (operation == LS_FLUSH && buffer != NULL))
        return LS_ERR_ARGUMENT;
    image->operation = operation;
    image->offset = offset;
    image->length = length;
    image->buffer = buffer;
    image->completion = completion;
    image->completion_context = completion_context;
    image->pending = true;
    return LS_OK;
}

enum ls_status bench_image_bind(struct bench_image *image, struct ls_volume *volume)
{
    struct ls_geometry geometry = {0};
    struct ls_backend backend = {image, submit};
    if (image == NULL || !image->opened)
        return LS_ERR_CLOSED;
    geometry.member_bytes = image->identity.bytes;
    geometry.logical_sector_bytes = (uint32_t)LS_BLOCK_BYTES;
    geometry.physical_sector_bytes = (uint32_t)LS_BLOCK_BYTES;
    geometry.buffer_alignment = 1;
    geometry.max_transfer_bytes = BENCH_TRANSFER_MAX;
    geometry.supports_flush = true;
    geometry.exclusively_owned = true;
    memcpy(geometry.identity, image->identity.member, LS_IDENTITY_BYTES);
    return ls_volume_open(volume, &geometry, image->identity.member, &backend);
}

bool bench_image_poll(struct bench_image *image)
{
    ls_backend_completion completion;
    void *context;
    uint64_t completed = 0;
    enum ls_status status = LS_OK;
    if (image == NULL || !image->pending)
        return false;
    completion = image->completion;
    context = image->completion_context;
    if (image->operation == LS_FLUSH) {
        image->stats.flushes++;
        if (sync_file(image->fd) < 0)
            status = LS_ERR_DURABILITY;
    } else {
        bool write = image->operation == LS_WRITE;
        if (write)
            image->stats.write_calls++;
        else
            image->stats.read_calls++;
        if (transfer_file(image->fd, write, image->offset, image->buffer,
                          image->length, &completed) < 0)
            status = LS_ERR_IO;
        if (write)
            image->stats.write_bytes += completed;
        else
            image->stats.read_bytes += completed;
    }
    image->pending = false;
    image->buffer = NULL;
    image->completion = NULL;
    image->completion_context = NULL;
    completion(context, status, completed);
    return true;
}

void bench_image_reset_stats(struct bench_image *image)
{
    if (image != NULL)
        memset(&image->stats, 0, sizeof(image->stats));
}

int bench_image_verify_reserve(struct bench_image *image)
{
    uint8_t buffer[4096];
    uint64_t completed;
    if (image == NULL || !image->opened || image->pending) {
        errno = image != NULL && image->pending ? EBUSY : EBADF;
        return -1;
    }
    for (uint64_t offset = 0; offset < LS_MEMBER_RESERVE_BYTES;
         offset += sizeof(buffer)) {
        if (transfer_file(image->fd, false, offset, buffer, sizeof(buffer),
                          &completed) < 0)
            return -1;
        for (size_t i = 0; i < sizeof(buffer); i++) {
            if (buffer[i] != RESERVE_SENTINEL) {
                errno = EILSEQ;
                return -1;
            }
        }
    }
    return 0;
}

int bench_image_close(struct bench_image *image)
{
    int fd;
    if (image == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (image->pending) {
        errno = EBUSY;
        return -1;
    }
    if (!image->opened)
        return 0;
    fd = image->fd;
    image->opened = false;
    image->fd = -1;
    return close(fd);
}
