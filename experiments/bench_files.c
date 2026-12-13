/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "bench_files.h"
#include "object_format.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static const unsigned char file_magic[8] = {'L', 'S', 'F', 'I', 'L', 'E', '0', '1'};
static const char metadata_name[] = "user.leafstor.cost";

static uint32_t get32(const unsigned char *p)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= (uint32_t)p[i] << (8u * i);
    return value;
}

static uint64_t get64(const unsigned char *p)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
        value |= (uint64_t)p[i] << (8u * i);
    return value;
}

static void put32(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (unsigned char)(value >> (8u * i));
}

static void put64(unsigned char *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i)
        p[i] = (unsigned char)(value >> (8u * i));
}

static int encode_name(const uint8_t *key, size_t key_len,
                       char name[2u * BENCH_FILES_KEY_MAX + 1u])
{
    static const char hex[] = "0123456789abcdef";
    if (key == NULL || key_len == 0 || key_len > BENCH_FILES_KEY_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < key_len; ++i) {
        name[2u * i] = hex[key[i] >> 4];
        name[2u * i + 1u] = hex[key[i] & 15u];
    }
    name[2u * key_len] = '\0';
    return 0;
}

static int transfer(struct bench_files *files, int fd, void *buffer, size_t len,
                    bool writing)
{
    unsigned char *p = buffer;
    size_t done = 0;
    while (done < len) {
        ssize_t count;
        if (writing) {
            ++files->stats.write_calls;
            count = write(fd, p + done, len - done);
        } else {
            ++files->stats.read_calls;
            count = read(fd, p + done, len - done);
        }
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (count == 0)
                errno = writing ? EIO : EBADMSG;
            return -1;
        }
        done += (size_t)count;
        if (writing)
            files->stats.write_bytes += (uint64_t)count;
        else
            files->stats.read_bytes += (uint64_t)count;
    }
    return 0;
}

static int sync_file(struct bench_files *files, int fd)
{
    int result;
    do {
        ++files->stats.flushes;
        result = fsync(fd);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int usable(struct bench_files *files)
{
    if (files == NULL || files->dirfd < 0) {
        errno = EBADF;
        return -1;
    }
    if (files->fenced) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int bench_files_open(struct bench_files *files, const char *path)
{
    return bench_files_open_mode(files, path, true);
}

int bench_files_open_mode(struct bench_files *files, const char *path, bool use_xattr)
{
    if (files == NULL || path == NULL) {
        errno = EINVAL;
        return -1;
    }
    memset(files, 0, sizeof(*files));
    files->dirfd = -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    int result = fstat(fd, &st);
    if (result == 0 && (!S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
                        (st.st_mode & 0077u) != 0)) {
        errno = EPERM;
        result = -1;
    }
    if (result == 0)
        result = flock(fd, LOCK_EX | LOCK_NB);
    if (result < 0) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
        return -1;
    }
    files->dirfd = fd;
    files->metadata_xattr = use_xattr;
    return 0;
}

int bench_files_put(struct bench_files *files, const uint8_t *key, size_t key_len,
                    const void *body, size_t len)
{
    char name[2u * BENCH_FILES_KEY_MAX + 1u];
    if (usable(files) < 0 || encode_name(key, key_len, name) < 0)
        return -1;
    if (len > LS_VALUE_MAX || (len != 0 && body == NULL)) {
        errno = EINVAL;
        return -1;
    }
    if (files->sequence == UINT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }

    size_t bytes = BENCH_FILES_HEADER_BYTES + len;
    unsigned char *record = malloc(bytes);
    if (record == NULL)
        return -1;
    memset(record, 0, BENCH_FILES_HEADER_BYTES);
    memcpy(record, file_magic, sizeof(file_magic));
    put64(record + 8, (uint64_t)len);
    put32(record + 16, ls_crc32c(body, len));
    put32(record + 20, ls_crc32c(record, BENCH_FILES_HEADER_BYTES));
    if (len != 0)
        memcpy(record + BENCH_FILES_HEADER_BYTES, body, len);

    char temporary[64];
    int formatted = snprintf(temporary, sizeof(temporary), ".put-%ld-%" PRIu64,
                             (long)getpid(), ++files->sequence);
    if (formatted < 0 || (size_t)formatted >= sizeof(temporary)) {
        free(record);
        errno = EOVERFLOW;
        return -1;
    }
    int fd = openat(files->dirfd, temporary,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        free(record);
        return -1;
    }
    bool renamed = false;
    int result = transfer(files, fd,
                          record + (files->metadata_xattr ? BENCH_FILES_HEADER_BYTES : 0u),
                          files->metadata_xattr ? len : bytes, true);
    if (result == 0 && files->metadata_xattr) {
        ++files->stats.xattr_calls;
        result = fsetxattr(fd, metadata_name, record, BENCH_FILES_HEADER_BYTES, 0);
        if (result == 0)
            files->stats.xattr_write_bytes += BENCH_FILES_HEADER_BYTES;
    }
    if (result == 0)
        result = sync_file(files, fd);
    int saved = errno;
    if (close(fd) < 0 && result == 0) {
        result = -1;
        saved = errno;
    }
    if (result == 0) {
        ++files->stats.renames;
        result = renameat(files->dirfd, temporary, files->dirfd, name);
        saved = errno;
        renamed = result == 0;
    }
    if (result == 0) {
        result = sync_file(files, files->dirfd);
        saved = errno;
    }
    if (result < 0) {
        /* A failed publication barrier has unknown outcome. A caller must not
         * retry on this handle or infer that the old value remains current. */
        files->fenced = true;
        if (!renamed)
            (void)unlinkat(files->dirfd, temporary, 0);
    }
    free(record);
    errno = saved;
    return result;
}

int bench_files_get(struct bench_files *files, const uint8_t *key, size_t key_len,
                    void *out, size_t capacity, size_t *out_len)
{
    if (out_len == NULL) {
        errno = EINVAL;
        return -1;
    }
    *out_len = 0;
    char name[2u * BENCH_FILES_KEY_MAX + 1u];
    if (usable(files) < 0 || encode_name(key, key_len, name) < 0)
        return -1;
    int fd = openat(files->dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    int result = fstat(fd, &st);
    size_t prefix_bytes = files->metadata_xattr ? 0u : BENCH_FILES_HEADER_BYTES;
    if (result == 0 && (!S_ISREG(st.st_mode) || st.st_nlink != 1 ||
                        st.st_size < (off_t)prefix_bytes ||
                        st.st_size > (off_t)(prefix_bytes + LS_VALUE_MAX))) {
        errno = EBADMSG;
        result = -1;
    }

    unsigned char header[BENCH_FILES_HEADER_BYTES];
    unsigned char *payload = NULL;
    size_t len = 0;
    if (result == 0) {
        if (files->metadata_xattr) {
            ++files->stats.xattr_calls;
            ssize_t received = fgetxattr(fd, metadata_name, header, sizeof(header));
            if (received < 0 || (size_t)received != sizeof(header)) {
                if (received >= 0 || errno == ENODATA)
                    errno = EBADMSG;
                result = -1;
            } else {
                files->stats.xattr_read_bytes += (uint64_t)received;
            }
        } else {
            result = transfer(files, fd, header, sizeof(header), false);
        }
    }
    if (result == 0) {
        uint32_t recorded_crc = get32(header + 20);
        put32(header + 20, 0);
        uint64_t recorded_len = get64(header + 8);
        if (memcmp(header, file_magic, sizeof(file_magic)) != 0 ||
            get64(header + 24) != 0 ||
            ls_crc32c(header, sizeof(header)) != recorded_crc ||
            recorded_len > LS_VALUE_MAX ||
            (uint64_t)st.st_size != prefix_bytes + recorded_len) {
            errno = EBADMSG;
            result = -1;
        } else {
            len = (size_t)recorded_len;
            if (len > capacity || (len != 0 && out == NULL)) {
                errno = EMSGSIZE;
                result = -1;
            }
        }
    }
    if (result == 0) {
        payload = malloc(len == 0 ? 1 : len);
        if (payload == NULL)
            result = -1;
    }
    if (result == 0)
        result = transfer(files, fd, payload, len, false);
    if (result == 0 && ls_crc32c(payload, len) != get32(header + 16)) {
        errno = EBADMSG;
        result = -1;
    }
    int saved = errno;
    if (close(fd) < 0 && result == 0) {
        saved = errno;
        result = -1;
    }
    if (result == 0) {
        if (len != 0)
            memcpy(out, payload, len);
        *out_len = len;
    }
    free(payload);
    errno = saved;
    return result;
}

int bench_files_close(struct bench_files *files)
{
    if (files == NULL || files->dirfd < 0) {
        errno = EBADF;
        return -1;
    }
    int fd = files->dirfd;
    files->dirfd = -1;
    return close(fd);
}

void bench_files_reset_stats(struct bench_files *files)
{
    memset(&files->stats, 0, sizeof(files->stats));
}
