/* SPDX-License-Identifier: Apache-2.0 */
#include "object_alloc.h"

#include <stdlib.h>
#include <string.h>

/* Temporary ownership records for the two recovery walks. A bitmap alone
 * cannot tell a shared immutable extent from a second, conflicting owner. */
struct ls_reference {
    struct ls_run run;
    unsigned slot;
    uint64_t bucket_id;  /* zero for catalog */
    uint64_t size;       /* zero for metadata */
    int64_t mtime_ns;
    uint32_t crc;
    uint8_t tag[16];
    size_t key_len;
    uint8_t key[];
};

static void mark_run(struct ls_allocator *a, struct ls_run run, bool used)
{
    for (uint64_t i = run.lba; i < run.lba + run.blocks; ++i) {
        uint8_t mask = (uint8_t)(1u << (i % 8));
        if (used)
            a->used[i / 8] |= mask;
        else
            a->used[i / 8] &= (uint8_t)~mask;
    }
}

bool ls_allocator_init(struct ls_allocator *a, uint64_t capacity)
{
    uint64_t bytes = capacity / 8 + (capacity % 8 != 0 ? 1u : 0u);

    if (capacity < 8 || bytes > SIZE_MAX)
        return false;
    a->used = calloc((size_t)bytes, 1);
    if (a->used == NULL)
        return false;
    a->capacity = capacity;
    mark_run(a, (struct ls_run){0, LS_PAGE_BLOCKS}, true);
    return true;
}

static void free_references(struct ls_allocator *a)
{
    for (size_t i = 0; i < a->count; ++i)
        free(a->refs[i]);
    free(a->refs);
    a->refs = NULL;
    a->count = a->limit = 0;
}

void ls_allocator_fini(struct ls_allocator *a)
{
    free_references(a);
    free(a->used);
    *a = (struct ls_allocator){0};
}

static enum ls_object_status track(struct ls_allocator *a, unsigned slot, uint64_t lba,
                                   uint64_t bucket_id, const struct ls_entry *entry)
{
    uint64_t blocks = entry == NULL ? LS_PAGE_BLOCKS : ls_payload_blocks(entry->size);
    size_t len = entry == NULL ? 0 : entry->key_len;
    struct ls_reference *ref;

    if (lba < LS_PAGE_BLOCKS || lba >= a->capacity || blocks == 0 ||
        blocks > a->capacity - lba || len > LS_KEY_MAX ||
        (entry == NULL && lba % LS_PAGE_BLOCKS != 0))
        return LS_OBJ_CORRUPT;
    if (a->count == a->limit) {
        /* Bounded by the two catalogs, one leaf per bucket and one run per key. */
        size_t capacity = a->limit == 0 ? 16 : a->limit * 2;
        struct ls_reference **refs = realloc(a->refs, capacity * sizeof(*refs));
        if (refs == NULL)
            return LS_OBJ_NO_MEMORY;
        a->refs = refs;
        a->limit = capacity;
    }
    ref = calloc(1, sizeof(*ref) + len);
    if (ref == NULL)
        return LS_OBJ_NO_MEMORY;
    ref->run = (struct ls_run){lba, blocks};
    ref->slot = slot;
    ref->bucket_id = bucket_id;
    if (entry != NULL) {
        ref->key_len = len;
        memcpy(ref->key, entry->key, len);
        ref->size = entry->size;
        ref->crc = entry->crc;
        ref->mtime_ns = entry->mtime_ns;
        memcpy(ref->tag, entry->tag, sizeof(ref->tag));
    }
    a->refs[a->count++] = ref;
    return LS_OBJ_OK;
}

enum ls_object_status ls_track_catalog(struct ls_allocator *a, unsigned slot, uint64_t lba)
{
    return track(a, slot, lba, 0, NULL);
}

enum ls_object_status ls_track_leaf(struct ls_allocator *a, unsigned slot,
                                    const struct ls_bucket *bucket, const struct ls_leaf *leaf)
{
    enum ls_object_status rc = track(a, slot, bucket->root, bucket->id, NULL);
    for (size_t i = 0; rc == LS_OBJ_OK && i < leaf->count; ++i) {
        const struct ls_entry *entry = &leaf->entries[i];
        if (entry->size != 0)
            rc = track(a, slot, entry->lba, bucket->id, entry);
    }
    return rc;
}

static int by_lba(const void *left, const void *right)
{
    const struct ls_reference *a = *(struct ls_reference *const *)left;
    const struct ls_reference *b = *(struct ls_reference *const *)right;
    if (a->run.lba != b->run.lba)
        return a->run.lba < b->run.lba ? -1 : 1;
    return (int)a->slot - (int)b->slot;
}

static bool shared(const struct ls_reference *a, const struct ls_reference *b)
{
    return a->slot != b->slot && a->run.lba == b->run.lba &&
           a->run.blocks == b->run.blocks && a->bucket_id == b->bucket_id &&
           a->size == b->size && a->crc == b->crc && a->mtime_ns == b->mtime_ns &&
           memcmp(a->tag, b->tag, sizeof(a->tag)) == 0 && a->key_len == b->key_len &&
           (a->key_len == 0 || memcmp(a->key, b->key, a->key_len) == 0);
}

enum ls_object_status ls_rebuild_allocations(struct ls_allocator *a)
{
    if (a->count == 0)
        return LS_OBJ_CORRUPT;
    qsort(a->refs, a->count, sizeof(*a->refs), by_lba);
    for (size_t i = 1; i < a->count; ++i) {
        const struct ls_reference *prev = a->refs[i - 1];
        const struct ls_reference *next = a->refs[i];
        if (prev->run.lba + prev->run.blocks > next->run.lba && !shared(prev, next))
            return LS_OBJ_CORRUPT;
    }
    for (size_t i = 0; i < a->count; ++i)
        mark_run(a, a->refs[i]->run, true);
    free_references(a);
    return LS_OBJ_OK;
}

uint64_t ls_reserve_run(struct ls_allocator *a, uint64_t blocks, uint64_t alignment)
{
    if (blocks == 0 || blocks > a->capacity || a->pending_count >= 3 ||
        (alignment != 1 && alignment != LS_PAGE_BLOCKS))
        return 0;
    /* capacity is bounded by the member's byte size divided by 4 KiB. */
    uint64_t start = LS_PAGE_BLOCKS;
    while (start <= a->capacity - blocks) {
        uint64_t i = start;
        while (i < start + blocks && (a->used[i / 8] & (1u << (i % 8))) == 0)
            ++i;
        if (i == start + blocks) {
            struct ls_run run = {start, blocks};
            mark_run(a, run, true);
            a->pending[a->pending_count++] = run;
            return start;
        }
        start = (i / alignment + 1) * alignment;
    }
    return 0;
}

void ls_discard_reservations(struct ls_allocator *a)
{
    while (a->pending_count != 0)
        mark_run(a, a->pending[--a->pending_count], false);
}
