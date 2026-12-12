/* SPDX-License-Identifier: Apache-2.0 */
#include "leafstor/block.h"

#include <string.h>

static bool power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

static enum ls_status admission(const struct ls_volume *volume)
{
    if (volume == NULL) {
        return LS_ERR_ARGUMENT;
    }
    if (volume->state == LS_VOLUME_CLOSED) {
        return LS_ERR_CLOSED;
    }
    if (volume->state == LS_VOLUME_FENCED) {
        return LS_ERR_FENCED;
    }
    return volume->pending ? LS_ERR_BUSY : LS_OK;
}

enum ls_status ls_volume_open(struct ls_volume *volume,
                              const struct ls_geometry *geometry,
                              const uint8_t expected_identity[LS_IDENTITY_BYTES],
                              const struct ls_backend *backend)
{
    uint64_t member_blocks;
    uint64_t capacity;
    struct ls_geometry saved_geometry;
    struct ls_backend saved_backend;

    if (volume == NULL || geometry == NULL || expected_identity == NULL ||
        backend == NULL || backend->submit == NULL) {
        return LS_ERR_ARGUMENT;
    }
    if (volume->state != LS_VOLUME_CLOSED || volume->pending) {
        return LS_ERR_BUSY;
    }
    if (memcmp(geometry->identity, expected_identity, LS_IDENTITY_BYTES) != 0) {
        return LS_ERR_IDENTITY;
    }
    if (!geometry->exclusively_owned) {
        return LS_ERR_BUSY;
    }
    if (!geometry->supports_flush ||
        !power_of_two(geometry->logical_sector_bytes) ||
        !power_of_two(geometry->physical_sector_bytes) ||
        geometry->logical_sector_bytes > LS_BLOCK_BYTES ||
        geometry->physical_sector_bytes > LS_BLOCK_BYTES ||
        !power_of_two(geometry->buffer_alignment) ||
        geometry->buffer_alignment > LS_BLOCK_BYTES ||
        geometry->max_transfer_bytes == 0 ||
        geometry->max_transfer_bytes % LS_BLOCK_BYTES != 0 ||
        geometry->max_transfer_bytes > SIZE_MAX) {
        return LS_ERR_UNSUPPORTED;
    }
    member_blocks = geometry->member_bytes / LS_BLOCK_BYTES;
    if (member_blocks < LS_MEMBER_RESERVE_BYTES / LS_BLOCK_BYTES + 8) {
        return LS_ERR_RANGE;
    }
    capacity = ((member_blocks - LS_MEMBER_RESERVE_BYTES / LS_BLOCK_BYTES) / 4) * 4;
    /* Subtract before rounding and adding the member displacement. The result
     * fits the supplied member size even when it is near UINT64_MAX. */
    saved_geometry = *geometry;
    saved_backend = *backend;
    memset(volume, 0, sizeof(*volume));
    volume->geometry = saved_geometry;
    volume->backend = saved_backend;
    volume->capacity_blocks = capacity;
    volume->state = LS_VOLUME_OPEN;
    return LS_OK;
}

void ls_volume_fence(struct ls_volume *volume, enum ls_status reason)
{
    if (volume != NULL && volume->state == LS_VOLUME_OPEN) {
        volume->state = LS_VOLUME_FENCED;
        volume->fence_reason = reason == LS_OK ? LS_ERR_FENCED : reason;
    }
}

static void finish(struct ls_volume *volume, enum ls_status status)
{
    ls_completion completion = volume->completion;
    void *context = volume->completion_context;
    uint64_t completed = volume->completed_bytes;

    volume->pending = false;
    volume->completion = NULL;
    volume->completion_context = NULL;
    volume->buffer = NULL;
    /* Completion may close, reopen or destroy the caller-owned volume. */
    completion(context, status, completed);
}

static enum ls_status submit_chunk(struct ls_volume *volume);

static void backend_done(void *context, enum ls_status status,
                         uint64_t transferred_bytes)
{
    struct ls_volume *volume = context;
    uint64_t expected = volume->operation == LS_FLUSH ? 0 : volume->chunk_bytes;

    if (volume->state == LS_VOLUME_FENCED) {
        finish(volume, volume->operation == LS_FLUSH ? LS_ERR_DURABILITY : LS_ERR_FENCED);
        return;
    }
    if (status != LS_OK || transferred_bytes != expected) {
        status = volume->operation == LS_FLUSH ? LS_ERR_DURABILITY : LS_ERR_IO;
        ls_volume_fence(volume, status);
        finish(volume, status);
        return;
    }
    if (volume->operation == LS_FLUSH) {
        finish(volume, LS_OK);
        return;
    }
    volume->completed_bytes += volume->chunk_bytes;
    if (volume->completed_bytes == volume->total_bytes) {
        finish(volume, LS_OK);
        return;
    }
    status = submit_chunk(volume);
    if (status != LS_OK) {
        /* Earlier chunks have completed. The whole request is already accepted
         * and may have changed media; even a resource failure is now partial. */
        ls_volume_fence(volume, LS_ERR_IO);
        finish(volume, LS_ERR_IO);
    }
}

static enum ls_status submit_chunk(struct ls_volume *volume)
{
    uint64_t remaining = volume->total_bytes - volume->completed_bytes;
    void *buffer = NULL;

    volume->chunk_bytes = remaining;
    if (volume->operation != LS_FLUSH) {
        if (remaining > volume->geometry.max_transfer_bytes) {
            volume->chunk_bytes = volume->geometry.max_transfer_bytes;
        }
        buffer = volume->buffer + (size_t)volume->completed_bytes;
    }
    return volume->backend.submit(volume->backend.context, volume->operation,
                                  volume->member_offset + volume->completed_bytes,
                                  volume->chunk_bytes, buffer, backend_done, volume);
}

static enum ls_status begin(struct ls_volume *volume, enum ls_operation operation,
                            uint64_t offset, uint64_t bytes, void *buffer,
                            ls_completion completion, void *context)
{
    enum ls_status status;

    volume->operation = operation;
    volume->member_offset = offset;
    volume->total_bytes = bytes;
    volume->completed_bytes = 0;
    volume->buffer = buffer;
    volume->completion = completion;
    volume->completion_context = context;
    volume->pending = true;
    status = submit_chunk(volume);
    if (status != LS_OK) {
        volume->pending = false;
        volume->completion = NULL;
        volume->completion_context = NULL;
        volume->buffer = NULL;
        /* No backend I/O has been accepted. Resource pressure is retryable;
         * device/flush errors require revalidation of the binding. */
        if (status == LS_ERR_IO || status == LS_ERR_DURABILITY ||
            status == LS_ERR_FENCED || status == LS_ERR_CLOSED ||
            status == LS_ERR_IDENTITY ||
            (operation == LS_FLUSH && status != LS_ERR_NOMEM && status != LS_ERR_BUSY)) {
            if (operation == LS_FLUSH) {
                status = LS_ERR_DURABILITY;
            }
            ls_volume_fence(volume, status);
        }
    }
    return status;
}

static enum ls_status transfer(struct ls_volume *volume, enum ls_operation operation,
                               uint64_t start_lba, uint64_t count, void *buffer,
                               size_t buffer_bytes, ls_completion completion,
                               void *context)
{
    uint64_t bytes;
    uint64_t offset;
    enum ls_status status = admission(volume);

    if (status != LS_OK) {
        return status;
    }
    if (completion == NULL || buffer == NULL || count == 0) {
        return LS_ERR_ARGUMENT;
    }
    if (start_lba >= volume->capacity_blocks ||
        count > volume->capacity_blocks - start_lba) {
        return LS_ERR_RANGE;
    }
    if (count > UINT64_MAX / LS_BLOCK_BYTES || count > SIZE_MAX / LS_BLOCK_BYTES ||
        start_lba > (UINT64_MAX - LS_MEMBER_RESERVE_BYTES) / LS_BLOCK_BYTES) {
        return LS_ERR_OVERFLOW;
    }
    bytes = count * LS_BLOCK_BYTES;
    offset = LS_MEMBER_RESERVE_BYTES + start_lba * LS_BLOCK_BYTES;
    if (bytes > volume->geometry.member_bytes - offset) {
        return LS_ERR_RANGE;
    }
    if (bytes != buffer_bytes ||
        (uintptr_t)buffer % volume->geometry.buffer_alignment != 0) {
        return LS_ERR_ARGUMENT;
    }
    return begin(volume, operation, offset, bytes, buffer, completion, context);
}

enum ls_status ls_volume_read(struct ls_volume *volume, uint64_t start_lba,
                              uint64_t count, void *buffer, size_t buffer_bytes,
                              ls_completion completion, void *context)
{
    return transfer(volume, LS_READ, start_lba, count, buffer, buffer_bytes,
                    completion, context);
}

enum ls_status ls_volume_write(struct ls_volume *volume, uint64_t start_lba,
                               uint64_t count, const void *buffer,
                               size_t buffer_bytes, ls_completion completion,
                               void *context)
{
    return transfer(volume, LS_WRITE, start_lba, count, (void *)buffer, buffer_bytes,
                    completion, context);
}

enum ls_status ls_volume_flush(struct ls_volume *volume,
                               ls_completion completion, void *context)
{
    enum ls_status status = admission(volume);

    if (status != LS_OK) {
        return status;
    }
    if (completion == NULL) {
        return LS_ERR_ARGUMENT;
    }
    return begin(volume, LS_FLUSH, LS_MEMBER_RESERVE_BYTES,
                 volume->capacity_blocks * LS_BLOCK_BYTES, NULL, completion, context);
}

enum ls_status ls_volume_close(struct ls_volume *volume)
{
    if (volume == NULL) {
        return LS_ERR_ARGUMENT;
    }
    if (volume->pending) {
        return LS_ERR_BUSY;
    }
    memset(volume, 0, sizeof(*volume));
    return LS_OK;
}

const char *ls_status_string(enum ls_status status)
{
    switch (status) {
    case LS_OK: return "ok";
    case LS_ERR_ARGUMENT: return "invalid argument or alignment";
    case LS_ERR_RANGE: return "outside volume";
    case LS_ERR_OVERFLOW: return "address or length overflow";
    case LS_ERR_UNSUPPORTED: return "unsupported geometry or barrier";
    case LS_ERR_IDENTITY: return "target identity mismatch";
    case LS_ERR_BUSY: return "busy or ownership unavailable";
    case LS_ERR_NOMEM: return "resource unavailable";
    case LS_ERR_IO: return "I/O failed or short transfer";
    case LS_ERR_DURABILITY: return "durability unknown";
    case LS_ERR_FENCED: return "volume fenced";
    case LS_ERR_CLOSED: return "volume closed";
    }
    return "unknown status";
}
