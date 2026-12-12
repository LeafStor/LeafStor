/* SPDX-License-Identifier: Apache-2.0 */
#include "leafstor/object.h"
#include "object_alloc.h"

#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

/* M1 serializes operations. A phase describes the outstanding volume request,
 * whose completion is the only way to advance this state machine. */
enum phase {
    SCAN_BLANK, READ_SLOTS, READ_CATALOG, WALK_LEAF, FIND_KEY, READ_BODY, STABILIZE_ROOTS,
    WRITE_BODY, WRITE_LEAF, WRITE_CATALOG, FLUSH_CONTENTS,
    WRITE_SLOT, WRITE_SECOND_INIT_SLOT, FLUSH_SLOT
};

struct ls_store {
    struct ls_volume *volume;
    uint8_t uuid[LS_UUID_BYTES];
    struct ls_allocator allocator;
    bool ready, read_only, stopped, needs_reopen_flush;

    /* Only publication after flush 2 can change the active catalog. */
    struct ls_slot slots[2], candidate;
    unsigned active, walking;
    struct ls_catalog catalog, next;
    struct ls_leaf leaf;
    size_t bucket_index, entry_index;
    uint64_t scan_position;

    struct ls_object_request request;
    ls_object_completion done;
    void *context;
    enum phase phase;
    bool in_flight, slot_submitted;
    size_t result_bytes;

    /* The block layer may require up to 4 KiB buffer alignment. */
    _Alignas(4096) uint8_t anchors[LS_PAGE_BYTES];
    _Alignas(4096) uint8_t catalog_page[LS_PAGE_BYTES];
    _Alignas(4096) uint8_t leaf_page[LS_PAGE_BYTES];
    _Alignas(4096) uint8_t data[LS_VALUE_MAX];
};

static bool all_zero(const uint8_t *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i)
        if (data[i] != 0)
            return false;
    return true;
}

struct ls_store *ls_store_create(struct ls_volume *volume, const uint8_t *uuid)
{
    if (volume == NULL || volume->state != LS_VOLUME_OPEN || volume->pending ||
        uuid == NULL || all_zero(uuid, LS_UUID_BYTES))
        return NULL;
    struct ls_store *s = aligned_alloc(_Alignof(struct ls_store), sizeof(*s));
    if (s == NULL)
        return NULL;
    memset(s, 0, sizeof(*s));
    s->volume = volume;
    memcpy(s->uuid, uuid, sizeof(s->uuid));
    return s;
}

enum ls_object_status ls_store_destroy(struct ls_store *s)
{
    if (s == NULL)
        return LS_OBJ_INVALID;
    if (s->done != NULL)
        return LS_OBJ_BUSY;
    ls_allocator_fini(&s->allocator);
    free(s);
    return LS_OBJ_OK;
}

uint64_t ls_store_generation(const struct ls_store *s)
{
    return s != NULL && s->ready ? s->slots[s->active].generation : 0;
}

bool ls_store_read_only(const struct ls_store *s)
{
    return s != NULL && s->read_only;
}

static void io_done(void *context, enum ls_status status, uint64_t bytes);

static enum ls_object_status issue(struct ls_store *s, enum phase phase,
                                   enum ls_operation op, uint64_t lba,
                                   uint64_t blocks, uint8_t *buffer)
{
    enum ls_status rc;
    size_t length = (size_t)(blocks * LS_BLOCK_BYTES);
    if (op == LS_READ)
        rc = ls_volume_read(s->volume, lba, blocks, buffer, length, io_done, s);
    else if (op == LS_WRITE)
        rc = ls_volume_write(s->volume, lba, blocks, buffer, length, io_done, s);
    else
        rc = ls_volume_flush(s->volume, io_done, s);
    if (rc != LS_OK)
        return LS_OBJ_IO;
    s->phase = phase;
    s->in_flight = true;
    if (phase == WRITE_SLOT)
        s->slot_submitted = true;
    return LS_OBJ_OK;
}

static enum ls_object_status read_catalog(struct ls_store *s)
{
    return issue(s, READ_CATALOG, LS_READ, s->slots[s->walking].catalog_lba,
                 LS_PAGE_BLOCKS, s->catalog_page);
}

static enum ls_object_status select_roots(struct ls_store *s)
{
    bool valid[2];
    if (!all_zero(s->anchors + 2 * LS_BLOCK_BYTES, 2 * LS_BLOCK_BYTES))
        return LS_OBJ_CORRUPT;
    for (unsigned i = 0; i < 2; ++i) {
        enum ls_object_status rc = ls_slot_decode(s->anchors + i * LS_BLOCK_BYTES,
            s->uuid, s->allocator.capacity, &s->slots[i]);
        if (rc != LS_OBJ_OK && rc != LS_OBJ_CORRUPT)
            return rc;
        valid[i] = rc == LS_OBJ_OK;
    }
    if (!valid[0] && !valid[1])
        return LS_OBJ_CORRUPT;
    s->read_only = !valid[0] || !valid[1];
    if (s->read_only) {
        /* Never repair a torn slot implicitly. Preserve the image for inspection. */
        s->walking = s->active = valid[0] ? 0u : 1u;
    } else {
        uint64_t a = s->slots[0].generation, b = s->slots[1].generation;
        if ((a == b && memcmp(s->anchors, s->anchors + LS_BLOCK_BYTES,
                              LS_BLOCK_BYTES) != 0) ||
            (a > b ? a - b : b - a) > 1)
            return LS_OBJ_CORRUPT;
        s->active = a >= b ? 0u : 1u;
        /* Two identical slots describe a single graph. Otherwise visit the
         * older graph first and keep it protected even after choosing the newer. */
        s->walking = a == b ? s->active : 1u - s->active;
    }
    return read_catalog(s);
}

static size_t find_bucket(const struct ls_catalog *catalog, const char *name)
{
    size_t low = 0, high = catalog->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (strcmp(catalog->buckets[mid].name, name) < 0)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

static enum ls_object_status walk_next(struct ls_store *s)
{
    if (s->bucket_index < s->next.count)
        return issue(s, WALK_LEAF, LS_READ, s->next.buckets[s->bucket_index].root,
                     LS_PAGE_BLOCKS, s->leaf_page);
    if (s->walking != s->active) {
        s->catalog = s->next;
        s->walking = s->active;
        return read_catalog(s);
    }
    /* M1 cannot delete, rename or reassign an existing bucket. */
    for (size_t i = 0; i < s->catalog.count; ++i) {
        const struct ls_bucket *old = &s->catalog.buckets[i];
        size_t pos = find_bucket(&s->next, old->name);
        if (pos == s->next.count || strcmp(s->next.buckets[pos].name, old->name) != 0 ||
            s->next.buckets[pos].id != old->id)
            return LS_OBJ_CORRUPT;
    }
    enum ls_object_status rc = ls_rebuild_allocations(&s->allocator);
    if (rc == LS_OBJ_OK) {
        s->catalog = s->next;
        s->ready = true;
        s->needs_reopen_flush = true;
    }
    return rc;
}

static enum ls_object_status visit_catalog(struct ls_store *s)
{
    const struct ls_slot *slot = &s->slots[s->walking];
    enum ls_object_status rc = ls_catalog_decode(s->catalog_page, s->uuid,
        s->allocator.capacity, slot, &s->next);
    if (rc != LS_OBJ_OK)
        return rc;
    rc = ls_track_catalog(&s->allocator, s->walking, slot->catalog_lba);
    s->bucket_index = 0;
    return rc == LS_OBJ_OK ? walk_next(s) : rc;
}

static enum ls_object_status visit_leaf(struct ls_store *s)
{
    const struct ls_bucket *bucket = &s->next.buckets[s->bucket_index];
    enum ls_object_status rc = ls_leaf_decode(s->leaf_page, s->uuid,
        s->allocator.capacity, s->slots[s->walking].generation, bucket, &s->leaf);
    if (rc != LS_OBJ_OK)
        return rc;
    rc = ls_track_leaf(&s->allocator, s->walking, bucket, &s->leaf);
    ++s->bucket_index;
    return rc == LS_OBJ_OK ? walk_next(s) : rc;
}

static enum ls_object_status write_catalog(struct ls_store *s)
{
    return issue(s, WRITE_CATALOG, LS_WRITE, s->candidate.catalog_lba,
                 LS_PAGE_BLOCKS, s->catalog_page);
}

static enum ls_object_status write_leaf(struct ls_store *s)
{
    return issue(s, WRITE_LEAF, LS_WRITE, s->next.buckets[s->bucket_index].root,
                 LS_PAGE_BLOCKS, s->leaf_page);
}

static enum ls_object_status write_private_blocks(struct ls_store *s)
{
    if (s->request.op == LS_OBJ_PUT && s->request.size != 0) {
        const struct ls_entry *entry = &s->leaf.entries[s->entry_index];
        return issue(s, WRITE_BODY, LS_WRITE, entry->lba, ls_payload_blocks(entry->size), s->data);
    }
    return write_leaf(s);
}

/* Reserve and encode the whole mutation before issuing its first write.
 * A full leaf, a missing aligned page or an invalid body cannot publish. */
static enum ls_object_status prepare_commit(struct ls_store *s)
{
    bool init = s->request.op == LS_OBJ_INIT;
    struct ls_slot *slot = &s->candidate;
    slot->generation = init ? 1 : ls_store_generation(s) + 1;
    enum ls_object_status rc;
    if (!init) {
        struct ls_bucket *bucket = &s->next.buckets[s->bucket_index];
        bucket->root = ls_reserve_run(&s->allocator, LS_PAGE_BLOCKS, LS_PAGE_BLOCKS);
        if (bucket->root == 0)
            return LS_OBJ_NO_SPACE;
        rc = ls_leaf_encode(s->leaf_page, s->uuid, slot->generation, bucket, &s->leaf);
        if (rc != LS_OBJ_OK)
            return rc;
    }
    slot->catalog_lba = ls_reserve_run(&s->allocator, LS_PAGE_BLOCKS, LS_PAGE_BLOCKS);
    if (slot->catalog_lba == 0)
        return LS_OBJ_NO_SPACE;
    rc = ls_catalog_encode(s->catalog_page, s->uuid, slot, &s->next, &slot->catalog_crc);
    if (rc != LS_OBJ_OK)
        return rc;
    rc = ls_slot_encode(s->anchors, s->uuid, s->allocator.capacity, slot);
    if (rc != LS_OBJ_OK)
        return rc;
    if (init)
        return write_catalog(s);
    /* A process restart may retain a volatile slot from an interrupted commit.
     * Persist the validated roots before overwriting a block that only the
     * previous on-media version of that slot could still reference. */
    if (s->needs_reopen_flush)
        return issue(s, STABILIZE_ROOTS, LS_FLUSH, 0, 0, NULL);
    return write_private_blocks(s);
}

static enum ls_object_status scan_blank(struct ls_store *s)
{
    uint64_t left = s->allocator.capacity - s->scan_position;
    if (left == 0) {
        s->next.count = 0;
        return prepare_commit(s);
    }
    uint64_t limit = sizeof(s->data) / LS_BLOCK_BYTES;
    return issue(s, SCAN_BLANK, LS_READ, s->scan_position,
                 left < limit ? left : limit, s->data);
}

static enum ls_object_status create_bucket(struct ls_store *s)
{
    size_t pos = s->bucket_index;
    s->next = s->catalog;
    struct ls_bucket *bucket = &s->next.buckets[pos];
    memmove(bucket + 1, bucket, (s->next.count - pos) * sizeof(*bucket));
    ++s->next.count;
    bucket->id = s->next.count;
    memcpy(bucket->name, s->request.bucket, strlen(s->request.bucket) + 1);
    s->leaf.count = 0;
    return prepare_commit(s);
}

static enum ls_object_status put_entry(struct ls_store *s, bool found)
{
    const struct ls_object_request *r = &s->request;
    size_t pos = s->entry_index;
    struct timespec now;
    if (!found && s->leaf.count == LS_ENTRIES_MAX)
        return LS_OBJ_FULL;
    struct ls_entry *entry = &s->leaf.entries[pos];
    if (!found) {
        memmove(entry + 1, entry, (s->leaf.count - pos) * sizeof(*entry));
        ++s->leaf.count;
    }
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->key, r->key, r->key_len);
    entry->key_len = r->key_len;
    entry->size = r->size;
    if (timespec_get(&now, TIME_UTC) != TIME_UTC || now.tv_sec < 0 ||
        now.tv_sec > (INT64_MAX - now.tv_nsec) / INT64_C(1000000000) ||
        getrandom(entry->tag, sizeof(entry->tag), GRND_NONBLOCK) != (ssize_t)sizeof(entry->tag))
        return LS_OBJ_IO;
    entry->mtime_ns = now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
    if (entry->size != 0) {
        uint64_t blocks = ls_payload_blocks(entry->size);
        entry->lba = ls_reserve_run(&s->allocator, blocks, 1);
        if (entry->lba == 0)
            return LS_OBJ_NO_SPACE;
        memcpy(s->data, r->body, r->body_len);
        memset(s->data + r->body_len, 0, (size_t)(blocks * LS_BLOCK_BYTES) - r->body_len);
        entry->crc = ls_crc32c(s->data, r->body_len);
    }
    s->next = s->catalog;
    s->result_bytes = r->body_len;
    return prepare_commit(s);
}

static enum ls_object_status lookup(struct ls_store *s)
{
    const struct ls_object_request *r = &s->request;
    const struct ls_bucket *bucket = &s->catalog.buckets[s->bucket_index];
    enum ls_object_status rc = ls_leaf_decode(s->leaf_page, s->uuid,
        s->allocator.capacity, ls_store_generation(s), bucket, &s->leaf);
    if (rc != LS_OBJ_OK) {
        /* A later commit in another bucket would carry this damaged root
         * forward into a catalog that recovery must reject. */
        s->stopped = true;
        return rc;
    }

    size_t low = 0, high = s->leaf.count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const struct ls_entry *item = &s->leaf.entries[mid];
        if (ls_key_compare(item->key, item->key_len, r->key, r->key_len) < 0)
            low = mid + 1;
        else
            high = mid;
    }
    s->entry_index = low;
    const struct ls_entry *entry = &s->leaf.entries[low];
    bool found = low < s->leaf.count &&
                 ls_key_compare(entry->key, entry->key_len, r->key, r->key_len) == 0;
    if (r->op == LS_OBJ_PUT)
        return put_entry(s, found);
    if (!found)
        return LS_OBJ_NOT_FOUND;
    if (entry->size > r->out_capacity)
        return LS_OBJ_LENGTH;
    if (entry->size == 0)
        return LS_OBJ_OK;
    return issue(s, READ_BODY, LS_READ, entry->lba, ls_payload_blocks(entry->size), s->data);
}

static enum ls_object_status complete_read(struct ls_store *s, size_t bytes)
{
    const struct ls_entry *entry = &s->leaf.entries[s->entry_index];
    size_t size = (size_t)entry->size;
    if (bytes < size || ls_crc32c(s->data, size) != entry->crc ||
        !all_zero(s->data + size, bytes - size))
        return LS_OBJ_CORRUPT;
    memcpy(s->request.out, s->data, size);
    s->result_bytes = size;
    return LS_OBJ_OK;
}

static void publish(struct ls_store *s)
{
    if (s->request.op == LS_OBJ_INIT) {
        s->active = 0;
        s->slots[1] = s->candidate;
    } else {
        s->active = 1u - s->active;
    }
    s->slots[s->active] = s->candidate;
    s->catalog = s->next;
    s->ready = true;
    s->allocator.pending_count = 0;
}

/* Called only after full completion of the current read, write or barrier. */
static enum ls_object_status advance(struct ls_store *s, size_t bytes)
{
    switch (s->phase) {
    case SCAN_BLANK:
        if (!all_zero(s->data, bytes))
            return LS_OBJ_NOT_EMPTY;
        s->scan_position += bytes / LS_BLOCK_BYTES;
        return scan_blank(s);
    case READ_SLOTS:
        return select_roots(s);
    case READ_CATALOG:
        return visit_catalog(s);
    case WALK_LEAF:
        return visit_leaf(s);
    case FIND_KEY:
        return lookup(s);
    case READ_BODY:
        return complete_read(s, bytes);
    case STABILIZE_ROOTS:
        s->needs_reopen_flush = false;
        return write_private_blocks(s);
    case WRITE_BODY:
        return write_leaf(s);
    case WRITE_LEAF:
        return write_catalog(s);
    case WRITE_CATALOG:
        return issue(s, FLUSH_CONTENTS, LS_FLUSH, 0, 0, NULL);
    case FLUSH_CONTENTS:
        return issue(s, WRITE_SLOT, LS_WRITE,
                     s->request.op == LS_OBJ_INIT ? 0 : 1u - s->active, 1, s->anchors);
    case WRITE_SLOT:
        if (s->request.op == LS_OBJ_INIT)
            return issue(s, WRITE_SECOND_INIT_SLOT, LS_WRITE, 1, 1, s->anchors);
        /* fall through */
    case WRITE_SECOND_INIT_SLOT:
        return issue(s, FLUSH_SLOT, LS_FLUSH, 0, 0, NULL);
    case FLUSH_SLOT:
        publish(s);
        return LS_OBJ_OK;
    }
    return LS_OBJ_IO;
}

static enum ls_object_status finish_request(struct ls_store *s, enum ls_object_status rc)
{
    if (rc != LS_OBJ_OK) {
        if (s->slot_submitted) {
            /* Publication may be durable already. Quarantine the private
             * runs and forbid another operation until a fresh recovery. */
            s->stopped = true;
            rc = LS_OBJ_UNKNOWN;
        } else {
            ls_discard_reservations(&s->allocator);
            if (rc == LS_OBJ_IO || s->volume->state != LS_VOLUME_OPEN)
                s->stopped = true;
        }
        if (!s->ready)
            ls_allocator_fini(&s->allocator);
    }
    s->done = NULL;
    s->context = NULL;
    return rc;
}

static void io_done(void *context, enum ls_status status, uint64_t bytes)
{
    struct ls_store *s = context;
    s->in_flight = false;
    enum ls_object_status rc = status == LS_OK ? advance(s, (size_t)bytes) : LS_OBJ_IO;
    if (s->in_flight)
        return;
    ls_object_completion done = s->done;
    void *caller = s->context;
    rc = finish_request(s, rc);
    /* Caller may submit another operation or destroy the store. */
    done(caller, rc, rc == LS_OBJ_OK ? s->result_bytes : 0);
}

static enum ls_object_status start_request(struct ls_store *s)
{
    const struct ls_object_request *r = &s->request;
    if (r->op == LS_OBJ_OPEN || r->op == LS_OBJ_INIT) {
        if (s->ready)
            return LS_OBJ_BUSY;
        if (!ls_allocator_init(&s->allocator, s->volume->capacity_blocks))
            return LS_OBJ_NO_MEMORY;
        s->scan_position = 0;
        s->read_only = false;
        s->catalog.count = 0;
        if (r->op == LS_OBJ_INIT)
            return scan_blank(s);
        return issue(s, READ_SLOTS, LS_READ, 0, LS_PAGE_BLOCKS, s->anchors);
    }
    if (r->op != LS_OBJ_PUT && r->op != LS_OBJ_GET && r->op != LS_OBJ_CREATE)
        return LS_OBJ_INVALID;
    if (!s->ready)
        return LS_OBJ_CLOSED;
    if (r->op != LS_OBJ_GET) {
        if (s->read_only)
            return LS_OBJ_READ_ONLY;
        if (ls_store_generation(s) == UINT64_MAX)
            return LS_OBJ_FULL;
    }
    if (!ls_bucket_valid(r->bucket))
        return LS_OBJ_INVALID;
    size_t pos = find_bucket(&s->catalog, r->bucket);
    bool found = pos < s->catalog.count && strcmp(s->catalog.buckets[pos].name, r->bucket) == 0;
    s->bucket_index = pos;
    if (r->op == LS_OBJ_CREATE) {
        if (found)
            return LS_OBJ_EXISTS;
        if (s->catalog.count == LS_BUCKETS_MAX)
            return LS_OBJ_FULL;
        return create_bucket(s);
    }
    if (!ls_key_valid(r->key, r->key_len))
        return LS_OBJ_INVALID;
    if (r->op == LS_OBJ_PUT) {
        if (r->size > LS_VALUE_MAX)
            return LS_OBJ_TOO_LARGE;
        if (r->body_len != r->size)
            return LS_OBJ_LENGTH;
        if (r->body == NULL && r->body_len != 0)
            return LS_OBJ_INVALID;
    } else if (r->out == NULL && r->out_capacity != 0) {
        return LS_OBJ_INVALID;
    }
    if (!found)
        return LS_OBJ_NOT_FOUND;
    return issue(s, FIND_KEY, LS_READ, s->catalog.buckets[pos].root,
                 LS_PAGE_BLOCKS, s->leaf_page);
}

enum ls_object_status ls_object_submit(struct ls_store *s,
                                       const struct ls_object_request *request,
                                       ls_object_completion done, void *context)
{
    if (s == NULL || request == NULL || done == NULL)
        return LS_OBJ_INVALID;
    if (s->done != NULL || s->volume->pending)
        return LS_OBJ_BUSY;
    if (s->stopped || s->volume->state != LS_VOLUME_OPEN)
        return LS_OBJ_CLOSED;

    s->request = *request;
    s->done = done;
    s->context = context;
    s->slot_submitted = false;
    s->result_bytes = 0;
    enum ls_object_status rc = start_request(s);
    return rc == LS_OBJ_OK ? rc : finish_request(s, rc);
}

const char *ls_object_status_string(enum ls_object_status status)
{
    switch (status) {
    case LS_OBJ_OK: return "ok";
    case LS_OBJ_INVALID: return "invalid input";
    case LS_OBJ_BUSY: return "store busy";
    case LS_OBJ_CLOSED: return "store unavailable";
    case LS_OBJ_NOT_EMPTY: return "volume is not blank";
    case LS_OBJ_NOT_FOUND: return "bucket or key not found";
    case LS_OBJ_EXISTS: return "bucket exists";
    case LS_OBJ_TOO_LARGE: return "object exceeds 1 MiB";
    case LS_OBJ_LENGTH: return "length mismatch";
    case LS_OBJ_FULL: return "metadata capacity exhausted";
    case LS_OBJ_NO_SPACE: return "no suitable free run";
    case LS_OBJ_NO_MEMORY: return "out of memory";
    case LS_OBJ_CORRUPT: return "integrity error";
    case LS_OBJ_IDENTITY: return "volume identity mismatch";
    case LS_OBJ_UNSUPPORTED: return "unsupported volume format";
    case LS_OBJ_IO: return "I/O failure before publication";
    case LS_OBJ_UNKNOWN: return "unknown commit outcome, recovery required";
    case LS_OBJ_READ_ONLY: return "degraded volume, read only";
    }
    return "invalid object status";
}
