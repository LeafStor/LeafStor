/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "bench_files.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static void run_mode(bool xattr)
{
    char directory[] = "/tmp/leafstor-files-test-XXXXXX";
    assert(mkdtemp(directory) != NULL);
    struct bench_files files, competing;
    assert(bench_files_open_mode(&files, directory, xattr) == 0);
    assert(bench_files_open_mode(&competing, directory, xattr) == -1);

    unsigned char original[4096], replacement[4096], out[4096];
    for (size_t i = 0; i < sizeof(original); ++i) {
        original[i] = (unsigned char)(i % 251u);
        replacement[i] = (unsigned char)(255u - original[i]);
    }
    const uint8_t key_a[] = {'a'};
    const uint8_t key_path[] = {'a', '/', 'b'};
    const uint8_t key_zero[] = {'a', '/', 'b', 0, 'c'};
    const uint8_t key_empty[] = {'e'};
    size_t bytes = 99;
    assert(bench_files_get(&files, key_a, sizeof(key_a), out, sizeof(out), &bytes) == -1);
    assert(errno == ENOENT && bytes == 0);

    assert(bench_files_put(&files, key_a, sizeof(key_a), original, sizeof(original)) == 0);
    assert(files.stats.flushes == 2 && files.stats.renames == 1);
    assert(files.stats.write_bytes == sizeof(original) + (xattr ? 0u : 32u));
    assert(files.stats.xattr_write_bytes == (xattr ? 32u : 0u));
    assert(bench_files_put(&files, key_path, sizeof(key_path), replacement,
                           sizeof(replacement)) == 0);
    assert(bench_files_put(&files, key_zero, sizeof(key_zero), original,
                           sizeof(original)) == 0);
    assert(bench_files_put(&files, key_empty, sizeof(key_empty), NULL, 0) == 0);
    assert(bench_files_get(&files, key_empty, sizeof(key_empty), NULL, 0, &bytes) == 0);
    assert(bytes == 0);

    assert(bench_files_get(&files, key_a, sizeof(key_a), out, sizeof(out), &bytes) == 0);
    assert(bytes == sizeof(original) && memcmp(out, original, bytes) == 0);
    assert(bench_files_get(&files, key_path, sizeof(key_path), out, sizeof(out), &bytes) == 0);
    assert(bytes == sizeof(replacement) && memcmp(out, replacement, bytes) == 0);
    assert(bench_files_get(&files, key_zero, sizeof(key_zero), out, sizeof(out), &bytes) == 0);
    assert(bytes == sizeof(original) && memcmp(out, original, bytes) == 0);

    assert(bench_files_put(&files, key_a, sizeof(key_a), replacement,
                           sizeof(replacement)) == 0);
    assert(bench_files_close(&files) == 0);
    assert(bench_files_open_mode(&files, directory, xattr) == 0);
    assert(bench_files_get(&files, key_a, sizeof(key_a), out, sizeof(out), &bytes) == 0);
    assert(bytes == sizeof(replacement) && memcmp(out, replacement, bytes) == 0);

    int fd = openat(files.dirfd, "61", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    assert(fd >= 0);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    assert(st.st_size == (off_t)(sizeof(original) + (xattr ? 0u : 32u)));
    unsigned char changed = (unsigned char)(replacement[0] ^ 1u);
    assert(pwrite(fd, &changed, 1, xattr ? 0 : 32) == 1);
    assert(close(fd) == 0);
    memset(out, 0xa5, sizeof(out));
    assert(bench_files_get(&files, key_a, sizeof(key_a), out, sizeof(out), &bytes) == -1);
    assert(errno == EBADMSG && bytes == 0);
    for (size_t i = 0; i < sizeof(out); ++i)
        assert(out[i] == 0xa5);

    assert(bench_files_put(&files, key_a, sizeof(key_a), replacement,
                           sizeof(replacement)) == 0);
    fd = openat(files.dirfd, "61", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    assert(fd >= 0);
    if (xattr) {
        unsigned char header[BENCH_FILES_HEADER_BYTES];
        assert(fgetxattr(fd, "user.leafstor.cost", header, sizeof(header)) ==
               (ssize_t)sizeof(header));
        header[0] ^= 1u;
        assert(fsetxattr(fd, "user.leafstor.cost", header, sizeof(header), 0) == 0);
    } else {
        changed = 0;
        assert(pwrite(fd, &changed, 1, 0) == 1);
    }
    assert(close(fd) == 0);
    assert(bench_files_get(&files, key_a, sizeof(key_a), out, sizeof(out), &bytes) == -1);
    assert(errno == EBADMSG && bytes == 0);
    for (size_t i = 0; i < sizeof(out); ++i)
        assert(out[i] == 0xa5);

    uint8_t too_long[BENCH_FILES_KEY_MAX + 1u];
    memset(too_long, 'z', sizeof(too_long));
    assert(bench_files_put(&files, too_long, sizeof(too_long), NULL, 0) == -1);
    assert(errno == EINVAL);
    bench_files_reset_stats(&files);
    assert(files.stats.write_bytes == 0 && files.stats.xattr_calls == 0);
    assert(unlinkat(files.dirfd, "61", 0) == 0);
    assert(unlinkat(files.dirfd, "612f62", 0) == 0);
    assert(unlinkat(files.dirfd, "612f620063", 0) == 0);
    assert(unlinkat(files.dirfd, "65", 0) == 0);
    assert(bench_files_close(&files) == 0);
    assert(rmdir(directory) == 0);
}

int main(void)
{
    run_mode(true);
    run_mode(false);
    puts("file baseline: xattr/header roundtrip, overwrite/reopen, exact byte keys, "
         "empty object, exclusive lock, header/payload corruption: passed");
    return 0;
}
