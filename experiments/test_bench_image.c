/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "bench_image.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct result {
    unsigned calls;
    enum ls_status status;
    uint64_t bytes;
};

static void complete(void *context, enum ls_status status, uint64_t bytes)
{
    struct result *result = context;
    result->calls++;
    result->status = status;
    result->bytes = bytes;
}

static void drain(struct bench_image *image, struct result *result)
{
    while (bench_image_poll(image))
        ;
    assert(result->calls == 1);
    assert(result->status == LS_OK);
}

int main(void)
{
    char directory[] = "/tmp/leafstor-bench-backend-XXXXXX";
    char path[256], alias[256], fifo[256];
    struct bench_image image = {0}, competing = {0};
    struct bench_identity identity, wrong;
    struct ls_volume volume = {0};
    struct result result = {0};
    const size_t length = 2u * 1024u * 1024u;
    unsigned char *expected = malloc(length), *actual = malloc(length);
    assert(expected != NULL && actual != NULL);
    assert(mkdtemp(directory) != NULL);
    assert(snprintf(path, sizeof(path), "%s/member", directory) > 0);
    assert(snprintf(alias, sizeof(alias), "%s/alias", directory) > 0);
    assert(snprintf(fifo, sizeof(fifo), "%s/fifo", directory) > 0);
    assert(bench_image_create(&image, path, UINT64_C(16) * 1024 * 1024,
                              &identity) == 0);
    assert(bench_image_create(&competing, path, identity.bytes, &wrong) == -1);
    assert(errno == EEXIST);
    assert(bench_image_open(&competing, path, &identity) == -1);
    assert(errno == EWOULDBLOCK || errno == EAGAIN);
    assert(bench_image_bind(&image, &volume) == LS_OK);
    for (size_t i = 0; i < length; i++)
        expected[i] = (unsigned char)(i % 251);
    assert(ls_volume_write(&volume, 0, length / (size_t)LS_BLOCK_BYTES,
                            expected, length, complete, &result) == LS_OK);
    assert(result.calls == 0);
    assert(image.stats.write_calls == 0);
    assert(bench_image_close(&image) == -1 && errno == EBUSY);
    assert(ls_volume_close(&volume) == LS_ERR_BUSY);
    drain(&image, &result);
    assert(result.bytes == length);
    assert(image.stats.write_calls == 2 && image.stats.write_bytes == length);
    result = (struct result){0};
    assert(ls_volume_flush(&volume, complete, &result) == LS_OK);
    assert(result.calls == 0);
    drain(&image, &result);
    assert(result.bytes == 0 && image.stats.flushes == 1);
    assert(ls_volume_close(&volume) == LS_OK);
    assert(bench_image_verify_reserve(&image) == 0);
    assert(bench_image_close(&image) == 0);
    wrong = identity;
    wrong.inode++;
    assert(bench_image_open(&image, path, &wrong) == -1 && errno == ESTALE);
    assert(symlink(path, alias) == 0);
    assert(bench_image_open(&image, alias, &identity) == -1);
    assert(mkfifo(fifo, 0600) == 0);
    assert(bench_image_open(&image, fifo, &identity) == -1 && errno == EINVAL);
    assert(bench_image_open(&image, path, &identity) == 0);
    assert(bench_image_bind(&image, &volume) == LS_OK);
    result = (struct result){0};
    assert(ls_volume_read(&volume, 0, length / (size_t)LS_BLOCK_BYTES,
                           actual, length, complete, &result) == LS_OK);
    drain(&image, &result);
    assert(memcmp(actual, expected, length) == 0);
    assert(image.stats.read_calls == 2 && image.stats.read_bytes == length);
    result = (struct result){0};
    assert(ls_volume_read(&volume, volume.capacity_blocks, 1, actual,
                           (size_t)LS_BLOCK_BYTES, complete, &result) == LS_ERR_RANGE);
    assert(result.calls == 0 && !bench_image_poll(&image));
    bench_image_reset_stats(&image);
    assert(image.stats.read_calls == 0 && image.stats.flushes == 0);
    /* A truncated disposable file produces a short read, deferred failure and
     * admission fencing through the unchanged LeafStor block core. */
    assert(ftruncate(image.fd, (off_t)LS_MEMBER_RESERVE_BYTES) == 0);
    result = (struct result){0};
    assert(ls_volume_read(&volume, 0, 1, actual, (size_t)LS_BLOCK_BYTES,
                           complete, &result) == LS_OK);
    assert(bench_image_poll(&image));
    assert(result.calls == 1 && result.status == LS_ERR_IO);
    assert(volume.state == LS_VOLUME_FENCED);
    assert(ls_volume_close(&volume) == LS_OK);
    assert(bench_image_verify_reserve(&image) == 0);
    assert(bench_image_close(&image) == 0);
    assert(bench_image_open(&image, path, &identity) == -1 && errno == ESTALE);
    assert(unlink(alias) == 0);
    assert(unlink(fifo) == 0);
    assert(unlink(path) == 0);
    assert(rmdir(directory) == 0);
    free(actual);
    free(expected);
    puts("bench image checks passed");
    return 0;
}
