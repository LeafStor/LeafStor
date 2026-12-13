/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_BENCH_FILES_H
#define LEAFSTOR_BENCH_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BENCH_FILES_KEY_MAX 100u
#define BENCH_FILES_HEADER_BYTES 32u

struct bench_files_stats {
    uint64_t read_calls, write_calls, read_bytes, write_bytes, flushes, renames;
    uint64_t xattr_calls, xattr_read_bytes, xattr_write_bytes;
};

struct bench_files {
    int dirfd;
    uint64_t sequence;
    bool fenced;
    bool metadata_xattr;
    struct bench_files_stats stats;
};

/* Experiment only. The caller creates a private mode-0700 directory. The
 * directory lock excludes cooperating instances, not unrelated programs.
 * Supported keys are 1..100 bytes, encoded as lowercase hex filenames; values
 * are 0..LS_VALUE_MAX bytes. The default stores a 32-byte checksummed header in
 * user.leafstor.cost, so exact-block payloads do not gain an extra data block.
 * Unsupported xattrs fail explicitly. No LIST or general filesystem API is provided.
 * Returns 0 on success and -1 with errno on failure. */
int bench_files_open(struct bench_files *files, const char *path);
int bench_files_open_mode(struct bench_files *files, const char *path, bool use_xattr);
int bench_files_put(struct bench_files *files, const uint8_t *key, size_t key_len,
                    const void *body, size_t len);
int bench_files_get(struct bench_files *files, const uint8_t *key, size_t key_len,
                    void *out, size_t capacity, size_t *out_len);
int bench_files_close(struct bench_files *files);
void bench_files_reset_stats(struct bench_files *files);

/* Logical POSIX transfer counts, not filesystem journal/metadata or device
 * traffic. Calls include failed attempts; bytes count successful transfers.
 * EINTR retries are counted as additional calls. */

#endif
