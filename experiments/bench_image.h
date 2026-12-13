/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_BENCH_IMAGE_H
#define LEAFSTOR_BENCH_IMAGE_H

#include "leafstor/block.h"

#include <stdbool.h>
#include <stdint.h>

/* Experiment-only, buffered POSIX I/O. Counts are backend requests and bytes,
 * not filesystem metadata traffic, hardware commands, or device NAND writes. */
struct bench_io_stats {
    uint64_t read_calls, write_calls, read_bytes, write_bytes, flushes;
};

/* Keep this identity outside the image, like the existing SPDK fixture
 * manifest. Reopen requires every field to match the originally created file. */
struct bench_identity {
    uint64_t device, inode, bytes;
    uint8_t member[LS_IDENTITY_BYTES];
};

/* Zero-initialize before first use. All functions run on the same owner thread.
 * The caller must close the ls_volume before closing this image. */
struct bench_image {
    int fd;
    bool opened, pending;
    struct bench_identity identity;
    struct bench_io_stats stats;
    enum ls_operation operation;
    uint64_t offset, length;
    void *buffer;
    ls_backend_completion completion;
    void *completion_context;
};

/* Return 0 on success, -1 with errno on failure. Existing paths are never
 * replaced. Create fully preallocates the file and writes a reserve sentinel.
 * Failed creation leaves its private file for the caller to inspect/remove. */
int bench_image_create(struct bench_image *image, const char *path,
                       uint64_t bytes, struct bench_identity *identity);
int bench_image_open(struct bench_image *image, const char *path,
                     const struct bench_identity *identity);
enum ls_status bench_image_bind(struct bench_image *image, struct ls_volume *volume);

/* Execute one accepted backend request, then deliver its deferred completion.
 * A completion can submit the next request. False means no work was pending. */
bool bench_image_poll(struct bench_image *image);
void bench_image_reset_stats(struct bench_image *image);

/* Sentinel verification performs reads outside the measured backend counters. */
int bench_image_verify_reserve(struct bench_image *image);
int bench_image_close(struct bench_image *image);

#endif
