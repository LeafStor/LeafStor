/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_BLOCK_H
#define LEAFSTOR_BLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LS_BLOCK_BYTES UINT64_C(4096)
#define LS_MEMBER_RESERVE_BYTES UINT64_C(4194304)
#define LS_IDENTITY_BYTES 16

enum ls_status {
    LS_OK = 0,
    LS_ERR_ARGUMENT,
    LS_ERR_RANGE,
    LS_ERR_OVERFLOW,
    LS_ERR_UNSUPPORTED,
    LS_ERR_IDENTITY,
    LS_ERR_BUSY,
    LS_ERR_NOMEM,
    LS_ERR_IO,
    LS_ERR_DURABILITY,
    LS_ERR_FENCED,
    LS_ERR_CLOSED
};

enum ls_operation { LS_READ, LS_WRITE, LS_FLUSH };
enum ls_volume_state { LS_VOLUME_CLOSED, LS_VOLUME_OPEN, LS_VOLUME_FENCED };

/* All sizes here are bytes. Identity must come from a verified backing target,
 * not merely an SPDK bdev name. This first profile has one fixed mapping. */
struct ls_geometry {
    uint64_t member_bytes;
    uint32_t logical_sector_bytes;
    uint32_t physical_sector_bytes;
    uint32_t buffer_alignment;
    uint64_t max_transfer_bytes;
    uint8_t identity[LS_IDENTITY_BYTES];
    bool supports_flush;
    bool exclusively_owned;
};

/* Backend contract:
 * - offsets/lengths are MEMBER BYTES, including the reserve displacement;
 * - a nonzero submit result means no I/O was issued and no callback follows;
 * - LS_OK means exactly one DEFERRED callback will follow on the owner thread;
 * - buffer/context stay alive until that callback; flush has a NULL buffer and
 *   offset/length describe the member-byte range whose writes must be flushed;
 * - successful read/write reports the bytes transferred; flush reports zero;
 * - flush success covers all earlier completed writes on this binding.
 * The caller must establish that the backend really provides these guarantees.
 */
typedef void (*ls_backend_completion)(void *context, enum ls_status status,
                                      uint64_t transferred_bytes);
struct ls_backend {
    void *context;
    enum ls_status (*submit)(void *context, enum ls_operation operation,
                             uint64_t member_offset_bytes, uint64_t length_bytes,
                             void *buffer, ls_backend_completion completion,
                             void *completion_context);
};

/* Caller callback: transfer success is NOT a durability acknowledgment.
 * Flush success establishes the barrier; object publication is a later layer.
 * On failure, transferred_bytes counts completed whole backend transfers only.
 */
typedef void (*ls_completion)(void *context, enum ls_status status,
                              uint64_t transferred_bytes);

/* Caller-owned, zero-initialize before first open. All access is on one owner
 * thread; one operation may be outstanding. Do not copy an open volume. */
struct ls_volume {
    struct ls_geometry geometry;
    struct ls_backend backend;
    uint64_t capacity_blocks;
    enum ls_volume_state state;
    enum ls_status fence_reason;
    bool pending;
    enum ls_operation operation;
    uint64_t member_offset;
    uint64_t total_bytes;
    uint64_t completed_bytes;
    uint64_t chunk_bytes;
    unsigned char *buffer;
    ls_completion completion;
    void *completion_context;
};

enum ls_status ls_volume_open(struct ls_volume *volume,
                              const struct ls_geometry *geometry,
                              const uint8_t expected_identity[LS_IDENTITY_BYTES],
                              const struct ls_backend *backend);
enum ls_status ls_volume_read(struct ls_volume *volume, uint64_t start_lba,
                              uint64_t count, void *buffer, size_t buffer_bytes,
                              ls_completion completion, void *context);
enum ls_status ls_volume_write(struct ls_volume *volume, uint64_t start_lba,
                               uint64_t count, const void *buffer,
                               size_t buffer_bytes, ls_completion completion,
                               void *context);
enum ls_status ls_volume_flush(struct ls_volume *volume,
                               ls_completion completion, void *context);
/* Removal/identity loss fences admission, even with an outstanding request. */
void ls_volume_fence(struct ls_volume *volume, enum ls_status reason);
/* Does not flush. Returns BUSY until the pending callback has drained. Backend
 * resources may only be released after this succeeds. Reopen needs revalidation. */
enum ls_status ls_volume_close(struct ls_volume *volume);
const char *ls_status_string(enum ls_status status);

#endif
