/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_OBJECT_FORMAT_H
#define LEAFSTOR_OBJECT_FORMAT_H

#include "leafstor/object.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LS_PAGE_BYTES 16384u
#define LS_BUCKETS_MAX 128u
/* At least a four-byte slot and 64 fixed bytes per cell. */
#define LS_ENTRIES_MAX 239u

/* In-memory values only. The format uses explicit little-endian fields. */
struct ls_slot {
    uint64_t generation, catalog_lba;
    uint32_t catalog_crc;
};

struct ls_bucket {
    uint64_t id, root;
    char name[LS_BUCKET_MAX + 1];
};

struct ls_catalog {
    size_t count;
    struct ls_bucket buckets[LS_BUCKETS_MAX];
};

struct ls_entry {
    uint8_t key[LS_KEY_MAX];
    size_t key_len;
    uint64_t size, lba;
    int64_t mtime_ns;
    uint8_t tag[16];
    uint32_t crc;
};

struct ls_leaf {
    size_t count;
    struct ls_entry entries[LS_ENTRIES_MAX];
};

uint32_t ls_crc32c(const void *data, size_t len);
bool ls_key_valid(const uint8_t *key, size_t len);
bool ls_bucket_valid(const char *name);
int ls_key_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);

/* All LBAs and capacity are in volume blocks. Slot buffers occupy one block,
 * catalog and leaf buffers occupy LS_PAGE_BYTES. Only use output on success.
 * LS_OBJ_CORRUPT from slot decode denotes a checksum failure or empty slot.
 * A checksum-valid but incompatible slot must stop recovery. */
enum ls_object_status ls_slot_encode(uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, const struct ls_slot *slot);
enum ls_object_status ls_slot_decode(const uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, struct ls_slot *slot);
enum ls_object_status ls_catalog_encode(uint8_t *buf, const uint8_t *uuid,
                                       const struct ls_slot *slot,
                                       const struct ls_catalog *catalog, uint32_t *crc_out);
enum ls_object_status ls_catalog_decode(const uint8_t *buf, const uint8_t *uuid,
                                       uint64_t capacity, const struct ls_slot *slot,
                                       struct ls_catalog *catalog);
enum ls_object_status ls_leaf_encode(uint8_t *buf, const uint8_t *uuid,
                                    uint64_t generation, const struct ls_bucket *bucket,
                                    const struct ls_leaf *leaf);
enum ls_object_status ls_leaf_decode(const uint8_t *buf, const uint8_t *uuid,
                                    uint64_t capacity, uint64_t generation,
                                    const struct ls_bucket *bucket, struct ls_leaf *leaf);

#endif
