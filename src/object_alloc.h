/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_OBJECT_ALLOC_H
#define LEAFSTOR_OBJECT_ALLOC_H

#include "object_format.h"

#define LS_PAGE_BLOCKS (LS_PAGE_BYTES / LS_BLOCK_BYTES)

struct ls_reference;
struct ls_run {
    uint64_t lba, blocks;
};

/* The two catalogs may share immutable allocations. Retain all successful
 * reservations until the next reopen, including replaced versions. */
struct ls_allocator {
    uint64_t capacity;
    uint8_t *used;
    struct ls_reference **refs;
    size_t count, limit;
    struct ls_run pending[3]; /* payload, root leaf, catalog */
    size_t pending_count;
};

static inline uint64_t ls_payload_blocks(uint64_t size)
{
    return size / LS_BLOCK_BYTES + (size % LS_BLOCK_BYTES != 0 ? 1u : 0u);
}

bool ls_allocator_init(struct ls_allocator *a, uint64_t capacity);
void ls_allocator_fini(struct ls_allocator *a);
enum ls_object_status ls_track_catalog(struct ls_allocator *a, unsigned slot, uint64_t lba);
enum ls_object_status ls_track_leaf(struct ls_allocator *a, unsigned slot,
                                    const struct ls_bucket *bucket, const struct ls_leaf *leaf);
enum ls_object_status ls_rebuild_allocations(struct ls_allocator *a);
uint64_t ls_reserve_run(struct ls_allocator *a, uint64_t blocks, uint64_t alignment);
void ls_discard_reservations(struct ls_allocator *a);

#endif
