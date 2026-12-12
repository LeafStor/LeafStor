/* SPDX-License-Identifier: Apache-2.0 */
#include "object_format.h"

#include <string.h>

/* Version 1, docs/format.md. */
enum {
    SLOT_CRC = 68, PAGE_CRC = 40, HEADER = 128, BUCKET_BYTES = 96,
    CELL_FIXED = 64, SLOT_BYTES = 4, CATALOG = 1, LEAF = 3
};

_Static_assert(LS_BLOCK_BYTES == 4096 && LS_PAGE_BYTES == 16384 &&
               LS_UUID_BYTES == 16 && LS_BUCKET_MAX == 63, "v1 field sizes");
_Static_assert(LS_ENTRIES_MAX == (LS_PAGE_BYTES - HEADER) / (SLOT_BYTES + CELL_FIXED),
               "leaf entry bound must agree with v1");

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | ((uint32_t)get16(p + 2) << 16);
}

static uint64_t get64(const uint8_t *p)
{
    return get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static bool zeroed(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t len)
{
    /* Four reflected Castagnoli steps per lookup, polynomial 0x82f63b78. */
    static const uint32_t table[16] = {
        0x00000000u, 0x105ec76fu, 0x20bd8edeu, 0x30e349b1u,
        0x417b1dbcu, 0x5125dad3u, 0x61c69362u, 0x7198540du,
        0x82f63b78u, 0x92a8fc17u, 0xa24bb5a6u, 0xb21572c9u,
        0xc38d26c4u, 0xd3d3e1abu, 0xe330a81au, 0xf36e6f75u
    };
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ table[crc & 15u];
        crc = (crc >> 4) ^ table[crc & 15u];
    }
    return crc;
}

uint32_t ls_crc32c(const void *data, size_t len)
{
    return ~crc_update(UINT32_MAX, data, len);
}

/* Check a complete record without modifying its stored checksum. */
static uint32_t record_crc(const uint8_t *p, size_t len, size_t offset)
{
    static const uint8_t zeros[4] = {0};
    uint32_t crc = crc_update(UINT32_MAX, p, offset);
    crc = crc_update(crc, zeros, sizeof(zeros));
    return ~crc_update(crc, p + offset + 4, len - offset - 4);
}

int ls_key_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    size_t len = alen < blen ? alen : blen;
    int cmp = len == 0 ? 0 : memcmp(a, b, len);
    return cmp != 0 ? cmp : (alen > blen) - (alen < blen);
}

bool ls_key_valid(const uint8_t *key, size_t len)
{
    if (key == NULL || len == 0 || len > LS_KEY_MAX)
        return false;
    for (size_t i = 0; i < len;) {
        uint8_t lead = key[i++];
        if (lead < 0x80)
            continue; /* Includes embedded NUL. */
        if (lead < 0xc2 || lead > 0xf4)
            return false;
        size_t rest = lead < 0xe0 ? 1u : (lead < 0xf0 ? 2u : 3u);
        if (len - i < rest)
            return false;
        /* Reject overlong encodings, surrogates and values above U+10FFFF. */
        if ((lead == 0xe0 && key[i] < 0xa0) || (lead == 0xed && key[i] > 0x9f) ||
            (lead == 0xf0 && key[i] < 0x90) || (lead == 0xf4 && key[i] > 0x8f))
            return false;
        for (size_t j = 0; j < rest; ++j) {
            if ((key[i++] & 0xc0u) != 0x80u)
                return false;
        }
    }
    return true;
}

bool ls_bucket_valid(const char *name)
{
    if (name == NULL || name[0] == '-')
        return false;
    for (size_t i = 0; i <= LS_BUCKET_MAX; ++i) {
        char c = name[i];
        if (c == '\0')
            return i > 0 && name[i - 1] != '-';
        if (!(c == '-' || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return false;
    }
    return false;
}

static bool page_fits(uint64_t lba, uint64_t capacity)
{
    return lba >= 4 && lba % 4 == 0 && lba < capacity && capacity - lba >= 4;
}

enum ls_object_status ls_slot_encode(uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, const struct ls_slot *slot)
{
    if (capacity % 4 != 0 || !page_fits(slot->catalog_lba, capacity) ||
        slot->generation == 0)
        return LS_OBJ_INVALID;
    memset(buf, 0, LS_BLOCK_BYTES);
    memcpy(buf, "LEAFSTOR", 8);
    put16(buf + 8, 1);
    put16(buf + 10, 80);
    memcpy(buf + 16, uuid, LS_UUID_BYTES);
    put64(buf + 32, capacity);
    put64(buf + 40, slot->generation);
    put64(buf + 48, slot->catalog_lba);
    put32(buf + 56, slot->catalog_crc);
    put32(buf + 60, LS_BLOCK_BYTES);
    put32(buf + 64, LS_PAGE_BYTES);
    put32(buf + SLOT_CRC, ls_crc32c(buf, LS_BLOCK_BYTES));
    return LS_OBJ_OK;
}

enum ls_object_status ls_slot_decode(const uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, struct ls_slot *slot)
{
    if (get32(buf + SLOT_CRC) != record_crc(buf, LS_BLOCK_BYTES, SLOT_CRC))
        return LS_OBJ_CORRUPT;
    if (memcmp(buf, "LEAFSTOR", 8) != 0 || get16(buf + 8) != 1 ||
        get16(buf + 10) != 80 || get32(buf + 12) != 0 ||
        get32(buf + 60) != LS_BLOCK_BYTES || get32(buf + 64) != LS_PAGE_BYTES ||
        !zeroed(buf + 72, LS_BLOCK_BYTES - 72))
        return LS_OBJ_UNSUPPORTED;
    if (memcmp(buf + 16, uuid, LS_UUID_BYTES) != 0)
        return LS_OBJ_IDENTITY;
    if (get64(buf + 32) != capacity || capacity % 4 != 0 ||
        get64(buf + 40) == 0 || !page_fits(get64(buf + 48), capacity))
        return LS_OBJ_UNSUPPORTED;
    slot->generation = get64(buf + 40);
    slot->catalog_lba = get64(buf + 48);
    slot->catalog_crc = get32(buf + 56);
    return LS_OBJ_OK;
}

static void page_init(uint8_t *buf, const uint8_t *uuid, uint8_t kind, uint64_t lba,
                      uint64_t generation, uint64_t owner, size_t count)
{
    memset(buf, 0, LS_PAGE_BYTES);
    memcpy(buf, "LSPG", 4);
    put16(buf + 4, 1);
    buf[6] = kind;
    put64(buf + 8, lba);
    put64(buf + 16, generation);
    put64(buf + 24, owner);
    put16(buf + 32, (uint16_t)count);
    memcpy(buf + 56, uuid, LS_UUID_BYTES);
}

static enum ls_object_status check_page(const uint8_t *buf, const uint8_t *uuid,
                                        uint8_t kind, uint64_t lba,
                                        uint64_t generation, uint64_t owner)
{
    if (get32(buf + PAGE_CRC) != record_crc(buf, LS_PAGE_BYTES, PAGE_CRC) ||
        memcmp(buf, "LSPG", 4) != 0)
        return LS_OBJ_CORRUPT;
    if (get16(buf + 4) != 1 || buf[6] != kind || buf[7] != 0)
        return LS_OBJ_UNSUPPORTED;
    if (memcmp(buf + 56, uuid, LS_UUID_BYTES) != 0)
        return LS_OBJ_IDENTITY;
    if (get64(buf + 8) != lba || get64(buf + 16) == 0 ||
        get64(buf + 16) > generation || get64(buf + 24) != owner ||
        !zeroed(buf + 44, 12) || !zeroed(buf + 72, HEADER - 72))
        return LS_OBJ_CORRUPT;
    return LS_OBJ_OK;
}

static bool catalog_valid(const struct ls_catalog *catalog,
                          uint64_t capacity, uint64_t catalog_lba)
{
    /* Bucket deletion is absent in M1, so IDs form a permutation of 1..count. */
    bool seen[LS_BUCKETS_MAX] = {false};
    for (size_t i = 0; i < catalog->count; ++i) {
        const struct ls_bucket *bucket = &catalog->buckets[i];
        if (bucket->id == 0 || bucket->id > catalog->count || seen[bucket->id - 1] ||
            !ls_bucket_valid(bucket->name) || !page_fits(bucket->root, capacity) ||
            bucket->root == catalog_lba ||
            (i > 0 && strcmp(catalog->buckets[i - 1].name, bucket->name) >= 0))
            return false;
        seen[bucket->id - 1] = true;
        for (size_t j = 0; j < i; ++j) {
            if (bucket->root == catalog->buckets[j].root)
                return false;
        }
    }
    return true;
}

enum ls_object_status ls_catalog_encode(uint8_t *buf, const uint8_t *uuid,
                                       const struct ls_slot *slot,
                                       const struct ls_catalog *catalog, uint32_t *crc_out)
{
    size_t count = catalog->count;
    if (count > LS_BUCKETS_MAX)
        return LS_OBJ_FULL;
    if (!page_fits(slot->catalog_lba, UINT64_MAX) || slot->generation == 0 ||
        !catalog_valid(catalog, UINT64_MAX, slot->catalog_lba))
        return LS_OBJ_INVALID;
    page_init(buf, uuid, CATALOG, slot->catalog_lba, slot->generation, 0, count);
    put16(buf + 36, (uint16_t)(HEADER + BUCKET_BYTES * count));
    put16(buf + 38, LS_PAGE_BYTES);
    for (size_t i = 0; i < count; ++i) {
        uint8_t *record = buf + HEADER + i * BUCKET_BYTES;
        const struct ls_bucket *bucket = &catalog->buckets[i];
        size_t len = strlen(bucket->name);
        put64(record, bucket->id);
        put64(record + 8, bucket->root);
        record[16] = (uint8_t)len;
        memcpy(record + 17, bucket->name, len);
    }
    *crc_out = ls_crc32c(buf, LS_PAGE_BYTES);
    put32(buf + PAGE_CRC, *crc_out);
    return LS_OBJ_OK;
}

enum ls_object_status ls_catalog_decode(const uint8_t *buf, const uint8_t *uuid,
                                       uint64_t capacity, const struct ls_slot *slot,
                                       struct ls_catalog *catalog)
{
    enum ls_object_status status = check_page(buf, uuid, CATALOG, slot->catalog_lba,
                                              slot->generation, 0);
    if (status != LS_OBJ_OK)
        return status;
    size_t count = get16(buf + 32);
    size_t end = HEADER + BUCKET_BYTES * count;
    if (!page_fits(slot->catalog_lba, capacity) || slot->catalog_crc != get32(buf + PAGE_CRC) ||
        count > LS_BUCKETS_MAX || get16(buf + 34) != 0 ||
        get16(buf + 36) != end || get16(buf + 38) != LS_PAGE_BYTES ||
        !zeroed(buf + end, LS_PAGE_BYTES - end))
        return LS_OBJ_CORRUPT;
    catalog->count = count;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *record = buf + HEADER + i * BUCKET_BYTES;
        struct ls_bucket *bucket = &catalog->buckets[i];
        size_t len = record[16];
        if (len == 0 || len > LS_BUCKET_MAX || memchr(record + 17, 0, len) != NULL ||
            !zeroed(record + 17 + len, BUCKET_BYTES - 17 - len))
            return LS_OBJ_CORRUPT;
        bucket->id = get64(record);
        bucket->root = get64(record + 8);
        memcpy(bucket->name, record + 17, len);
        bucket->name[len] = '\0';
    }
    return catalog_valid(catalog, capacity, slot->catalog_lba) ? LS_OBJ_OK : LS_OBJ_CORRUPT;
}

static bool leaf_valid(const struct ls_leaf *leaf, uint64_t root, uint64_t capacity)
{
    for (size_t i = 0; i < leaf->count; ++i) {
        const struct ls_entry *entry = &leaf->entries[i];
        if (!ls_key_valid(entry->key, entry->key_len) || entry->size > LS_VALUE_MAX)
            return false;
        if (i > 0) {
            const struct ls_entry *prev = &leaf->entries[i - 1];
            if (ls_key_compare(prev->key, prev->key_len, entry->key, entry->key_len) >= 0)
                return false;
        }
        if (entry->size == 0) {
            if (entry->lba != 0 || entry->crc != 0)
                return false;
            continue;
        }
        uint64_t blocks = 1 + (entry->size - 1) / LS_BLOCK_BYTES;
        if (entry->lba < 4 || entry->lba >= capacity || blocks > capacity - entry->lba ||
            (entry->lba < root + 4 && entry->lba + blocks > root))
            return false;
    }
    return true;
}

/* Sorted keys share exactly the prefix of the two endpoints. */
static size_t common_prefix(const struct ls_leaf *leaf)
{
    if (leaf->count == 0)
        return 0;
    const struct ls_entry *first = &leaf->entries[0];
    const struct ls_entry *last = &leaf->entries[leaf->count - 1];
    size_t len = 0;
    while (len < first->key_len && len < last->key_len && first->key[len] == last->key[len])
        ++len;
    return len;
}

enum ls_object_status ls_leaf_encode(uint8_t *buf, const uint8_t *uuid,
                                    uint64_t generation, const struct ls_bucket *bucket,
                                    const struct ls_leaf *leaf)
{
    if (leaf->count > LS_ENTRIES_MAX)
        return LS_OBJ_FULL;
    if (generation == 0 || bucket->id == 0 || !page_fits(bucket->root, UINT64_MAX) ||
        !leaf_valid(leaf, bucket->root, UINT64_MAX))
        return LS_OBJ_INVALID;

    size_t prefix = common_prefix(leaf);
    size_t end = HEADER + prefix + SLOT_BYTES * leaf->count;
    size_t packed = LS_PAGE_BYTES;
    page_init(buf, uuid, LEAF, bucket->root, generation, bucket->id, leaf->count);
    put16(buf + 34, (uint16_t)prefix);
    put16(buf + 36, (uint16_t)end);
    if (prefix != 0)
        memcpy(buf + HEADER, leaf->entries[0].key, prefix);
    for (size_t i = 0; i < leaf->count; ++i) {
        const struct ls_entry *entry = &leaf->entries[i];
        size_t suffix = entry->key_len - prefix;
        size_t length = CELL_FIXED + suffix;
        if (length > packed - end)
            return LS_OBJ_FULL;
        packed -= length;
        uint8_t *slot = buf + HEADER + prefix + i * SLOT_BYTES;
        uint8_t *cell = buf + packed;
        put16(slot, (uint16_t)packed);
        put16(slot + 2, (uint16_t)length);
        put16(cell, (uint16_t)suffix);
        cell[2] = entry->size == 0 ? 0 : 1;
        put64(cell + 8, entry->size);
        put64(cell + 16, (uint64_t)entry->mtime_ns);
        memcpy(cell + 24, entry->tag, sizeof(entry->tag));
        put64(cell + 40, entry->lba);
        put32(cell + 48, (uint32_t)entry->size);
        put32(cell + 52, entry->crc);
        memcpy(cell + CELL_FIXED, entry->key + prefix, suffix);
    }
    put16(buf + 38, (uint16_t)packed);
    put32(buf + PAGE_CRC, ls_crc32c(buf, LS_PAGE_BYTES));
    return LS_OBJ_OK;
}

static enum ls_object_status decode_cell(const uint8_t *cell, size_t length,
                                         const uint8_t *prefix, size_t prefix_len,
                                         struct ls_entry *entry)
{
    size_t suffix = get16(cell);
    if (suffix != length - CELL_FIXED || suffix > LS_KEY_MAX - prefix_len ||
        !zeroed(cell + 3, 5) || !zeroed(cell + 56, 8))
        return LS_OBJ_CORRUPT;
    if (cell[2] > 1)
        return LS_OBJ_UNSUPPORTED;
    entry->size = get64(cell + 8);
    if ((cell[2] == 0) != (entry->size == 0) || get32(cell + 48) != entry->size)
        return LS_OBJ_CORRUPT;
    /* Decode the signed time without an out-of-range unsigned-to-signed cast. */
    uint64_t bits = get64(cell + 16);
    entry->mtime_ns = bits <= INT64_MAX ? (int64_t)bits : -1 - (int64_t)(UINT64_MAX - bits);
    memcpy(entry->tag, cell + 24, sizeof(entry->tag));
    entry->lba = get64(cell + 40);
    entry->crc = get32(cell + 52);
    entry->key_len = prefix_len + suffix;
    memcpy(entry->key, prefix, prefix_len);
    memcpy(entry->key + prefix_len, cell + CELL_FIXED, suffix);
    return LS_OBJ_OK;
}

enum ls_object_status ls_leaf_decode(const uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, uint64_t generation,
                                    const struct ls_bucket *bucket, struct ls_leaf *leaf)
{
    enum ls_object_status status = check_page(buf, uuid, LEAF, bucket->root,
                                              generation, bucket->id);
    if (status != LS_OBJ_OK)
        return status;
    size_t count = get16(buf + 32);
    size_t prefix = get16(buf + 34);
    size_t end = HEADER + prefix + count * SLOT_BYTES;
    size_t packed = get16(buf + 38);
    if (bucket->id == 0 || !page_fits(bucket->root, capacity) ||
        count > LS_ENTRIES_MAX || prefix > LS_KEY_MAX || get16(buf + 36) != end ||
        end > packed || packed > LS_PAGE_BYTES || !zeroed(buf + end, packed - end))
        return LS_OBJ_CORRUPT;

    /* Slots are in key order. Their physical cell offsets need not be sorted.
     * Check disjoint ranges and their total size to rule out overlaps and holes. */
    const uint8_t *slots = buf + HEADER + prefix;
    size_t bytes = 0;
    leaf->count = count;
    for (size_t i = 0; i < count; ++i) {
        size_t off = get16(slots + i * SLOT_BYTES);
        size_t len = get16(slots + i * SLOT_BYTES + 2);
        if (off < packed || off > LS_PAGE_BYTES || len < CELL_FIXED ||
            len > LS_PAGE_BYTES - off)
            return LS_OBJ_CORRUPT;
        for (size_t j = 0; j < i; ++j) {
            size_t other = get16(slots + j * SLOT_BYTES);
            size_t other_len = get16(slots + j * SLOT_BYTES + 2);
            if (other < off + len && off < other + other_len)
                return LS_OBJ_CORRUPT;
        }
        status = decode_cell(buf + off, len, buf + HEADER, prefix, &leaf->entries[i]);
        if (status != LS_OBJ_OK)
            return status;
        bytes += len;
    }
    if (bytes != LS_PAGE_BYTES - packed || !leaf_valid(leaf, bucket->root, capacity) ||
        common_prefix(leaf) != prefix)
        return LS_OBJ_CORRUPT;
    return LS_OBJ_OK;
}
