/* SPDX-License-Identifier: Apache-2.0 */
#include "object_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: requirement failed: %s\n", __func__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const uint8_t uuid[16] = {5, 7, 11, 13};
static const struct ls_bucket owner = {.id = 1, .root = 100, .name = "lab"};
static uint8_t page[16384];
static struct ls_leaf input, output;

/* Independent slow checksum for hand-built records and structurally invalid
 * pages with valid checksums. */
static uint32_t seal(uint8_t *record, size_t len, size_t offset)
{
    uint32_t crc = UINT32_MAX;
    memset(record + offset, 0, 4);
    for (size_t i = 0; i < len; ++i) {
        crc ^= record[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0x82f63b78u : 0u);
    }
    crc = ~crc;
    for (unsigned i = 0; i < 4; ++i)
        record[offset + i] = (uint8_t)(crc >> (8 * i));
    return crc;
}

static void test_slot(void)
{
    const struct ls_slot slot = {UINT64_C(0x123456789abcdef0), 4, 0x12345678u};
    struct ls_slot decoded;
    uint8_t buf[4096] = {0};
    uint8_t expected[4096] = {
        'L','E','A','F','S','T','O','R', 1, 0, 80,
        [16] = 5, 7, 11, 13, [32] = 0, 1,
        [40] = 0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12, 4,
        [56] = 0x78, 0x56, 0x34, 0x12, 0, 16, 0, 0, 0, 64
    };
    CHECK(ls_crc32c(NULL, 0) == 0);
    CHECK(ls_crc32c("123456789", 9) == 0xe3069283u);
    CHECK(ls_slot_decode(buf, uuid, 256, &decoded) == LS_OBJ_CORRUPT);
    CHECK(ls_slot_encode(buf, uuid, 256, &slot) == LS_OBJ_OK);
    seal(expected, sizeof(expected), 68);
    CHECK(memcmp(buf, expected, sizeof(buf)) == 0);
    CHECK(ls_slot_decode(buf, uuid, 256, &decoded) == LS_OBJ_OK);
    CHECK(decoded.generation == slot.generation && decoded.catalog_lba == 4 &&
          decoded.catalog_crc == slot.catalog_crc);
    CHECK(ls_slot_decode(buf, uuid, 512, &decoded) == LS_OBJ_UNSUPPORTED);
    buf[16] ^= 1;
    CHECK(ls_slot_decode(buf, uuid, 256, &decoded) == LS_OBJ_CORRUPT);
    seal(buf, sizeof(buf), 68);
    CHECK(ls_slot_decode(buf, uuid, 256, &decoded) == LS_OBJ_IDENTITY);
    const size_t invalid[] = {0, 8, 10, 12, 48, 60, 64, 72, 4095};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        memcpy(buf, expected, sizeof(buf));
        buf[invalid[i]] ^= 1;
        seal(buf, sizeof(buf), 68);
        CHECK(ls_slot_decode(buf, uuid, 256, &decoded) == LS_OBJ_UNSUPPORTED);
    }
}

static void test_catalog(void)
{
    struct ls_catalog catalog = {0}, decoded;
    struct ls_slot slot = {.generation = 129, .catalog_lba = 4};
    CHECK(ls_bucket_valid("a") && ls_bucket_valid("7-a-b-3"));
    CHECK(!ls_bucket_valid(NULL) && !ls_bucket_valid("") && !ls_bucket_valid("a.b"));
    CHECK(!ls_bucket_valid("A") && !ls_bucket_valid("-a") && !ls_bucket_valid("a-"));
    CHECK(ls_catalog_encode(page, uuid, &slot, &catalog, &slot.catalog_crc) == LS_OBJ_OK);
    CHECK(ls_catalog_decode(page, uuid, 520, &slot, &decoded) == LS_OBJ_OK);
    CHECK(decoded.count == 0);
    catalog.count = 128;
    for (unsigned i = 0; i < 128; ++i) {
        struct ls_bucket *b = &catalog.buckets[i];
        b->id = 128 - i;
        b->root = 8 + 4 * i;
        CHECK(snprintf(b->name, sizeof(b->name), "bucket-%03u", i) == 10);
    }
    CHECK(ls_catalog_encode(page, uuid, &slot, &catalog, &slot.catalog_crc) == LS_OBJ_OK);
    CHECK(page[6] == 1 && page[128] == 128 && page[136] == 8 && page[144] == 10);
    CHECK(memcmp(page + 145, "bucket-000", 10) == 0);
    CHECK(ls_catalog_decode(page, uuid, 520, &slot, &decoded) == LS_OBJ_OK);
    CHECK(decoded.count == 128 && decoded.buckets[127].id == 1 &&
          decoded.buckets[127].root == 516 && strcmp(decoded.buckets[127].name, "bucket-127") == 0);
    CHECK(ls_catalog_decode(page, uuid, 516, &slot, &decoded) == LS_OBJ_CORRUPT);
    slot.catalog_crc ^= 1;
    CHECK(ls_catalog_decode(page, uuid, 520, &slot, &decoded) == LS_OBJ_CORRUPT);
    const size_t invalid[] = {32, 34, 36, 44, 48, 127, 128, 136, 144, 145, 155, 223, 16383};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(ls_catalog_encode(page, uuid, &slot, &catalog, &slot.catalog_crc) == LS_OBJ_OK);
        page[invalid[i]] ^= 0x80;
        slot.catalog_crc = seal(page, sizeof(page), 40);
        CHECK(ls_catalog_decode(page, uuid, 520, &slot, &decoded) == LS_OBJ_CORRUPT);
    }
    catalog.buckets[1].id = 128;
    CHECK(ls_catalog_encode(page, uuid, &slot, &catalog, &slot.catalog_crc) == LS_OBJ_INVALID);
    catalog.count = 129;
    CHECK(ls_catalog_encode(page, uuid, &slot, &catalog, &slot.catalog_crc) == LS_OBJ_FULL);
}

static void set_key(struct ls_entry *entry, const char *key)
{
    entry->key_len = strlen(key);
    memcpy(entry->key, key, entry->key_len);
}

static unsigned read16(size_t off)
{
    return page[off] + 256u * page[off + 1];
}

static void test_leaf_layout(void)
{
    /* F01 byte positions are taken directly from docs/format.md. */
    input.count = 2;
    set_key(&input.entries[0], "photo/2026/a.jpg");
    set_key(&input.entries[1], "photo/2026/b.jpg");
    input.entries[0].size = input.entries[1].size = 4096;
    input.entries[0].lba = 8192;
    input.entries[1].lba = 32768;
    input.entries[0].mtime_ns = INT64_MIN;
    input.entries[1].mtime_ns = INT64_MAX;
    input.entries[1].tag[15] = 192;
    input.entries[1].crc = 0xdeadbeefu;
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    CHECK(page[6] == 3 && page[8] == 100 && page[16] == 3 && page[24] == 1);
    CHECK(read16(32) == 2 && read16(34) == 11);
    CHECK(read16(36) == 147 && read16(38) == 16246);
    CHECK(memcmp(page + 128, "photo/2026/", 11) == 0);
    CHECK(read16(139) == 16315 && read16(141) == 69);
    CHECK(read16(143) == 16246 && read16(145) == 69);
    CHECK(memcmp(page + 16310, "b.jpg", 5) == 0);
    CHECK(memcmp(page + 16379, "a.jpg", 5) == 0);
    CHECK(page[16246 + 2] == 1 && read16(16246 + 40) == 32768 &&
          read16(16246 + 48) == 4096 && read16(16246 + 52) == 0xbeef);
    CHECK(ls_leaf_decode(page, uuid, 65536, 4, &owner, &output) == LS_OBJ_OK);
    CHECK(output.count == 2 && output.entries[0].mtime_ns == INT64_MIN &&
          output.entries[1].mtime_ns == INT64_MAX && output.entries[1].tag[15] == 192);
    /* F02 adding a smaller key shrinks the common prefix. */
    input.entries[2] = input.entries[1];
    input.entries[1] = input.entries[0];
    memset(&input.entries[0], 0, sizeof(input.entries[0]));
    set_key(&input.entries[0], "photo/2025/z.jpg");
    input.count = 3;
    CHECK(ls_leaf_encode(page, uuid, 4, &owner, &input) == LS_OBJ_OK);
    CHECK(read16(34) == 9 && memcmp(page + 128, "photo/202", 9) == 0);
    CHECK(ls_leaf_decode(page, uuid, 65536, 4, &owner, &output) == LS_OBJ_OK);
    CHECK(output.entries[0].size == 0 && output.entries[1].lba == 8192 &&
          output.entries[2].lba == 32768);
    input.count = 2;
    input.entries[0] = output.entries[1];
    input.entries[1] = output.entries[2];
    CHECK(ls_leaf_encode(page, uuid, 5, &owner, &input) == LS_OBJ_OK);
    CHECK(read16(34) == 11 && read16(139) == 16315 && read16(143) == 16246);
    CHECK(memcmp(page + 16379, "a.jpg", 5) == 0 && memcmp(page + 16310, "b.jpg", 5) == 0);
}

static void test_leaf_validation(void)
{
    memset(&input, 0, sizeof(input));
    input.count = 2;
    set_key(&input.entries[0], "a");
    set_key(&input.entries[1], "ab");
    input.entries[1].size = 4097;
    input.entries[1].lba = 200;
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    CHECK(read16(34) == 1 && read16(131) == 64 && read16(135) == 65);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_OK);
    CHECK(ls_leaf_decode(page, uuid, 200, 3, &owner, &output) == LS_OBJ_CORRUPT);
    CHECK(ls_leaf_decode(page, uuid, 204, 2, &owner, &output) == LS_OBJ_CORRUPT);
    /* A 4097-byte extent beginning at LBA 99 would overlap its leaf at 100. */
    page[16255 + 40] = 99;
    seal(page, sizeof(page), 40);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_CORRUPT);
    /* F04 and F08. Corrupt individual fields, then repair the checksum. */
    const size_t bad[] = {
        8, 16, 24, 33, 34, 37, 38, 129, 130, 131, 136, 137,
        16255, 16255 + 3, 16255 + 8, 16255 + 47, 16255 + 48, 16255 + 56,
        16320 + 40, 16320 + 52
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
        page[bad[i]] ^= 0x80;
        CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_CORRUPT);
        seal(page, sizeof(page), 40);
        CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_CORRUPT);
    }
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    page[133]++; /* Shift the second cell one byte into the first. */
    seal(page, sizeof(page), 40);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_CORRUPT);
    const size_t unsupported[] = {4, 6, 7, 16255 + 2};
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
        page[unsupported[i]] = 2;
        seal(page, sizeof(page), 40);
        CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_UNSUPPORTED);
    }
}

static void test_key_boundaries(void)
{
    static const uint8_t zeros[1025] = {0};
    CHECK(ls_key_valid(zeros, 1) && ls_key_valid(zeros, 1024));
    CHECK(!ls_key_valid(zeros, 0) && !ls_key_valid(zeros, 1025));
    CHECK(ls_key_valid((const uint8_t *)"\xf4\x8f\xbf\xbf", 4));
    CHECK(!ls_key_valid((const uint8_t *)"\xc0\x80", 2));
    CHECK(!ls_key_valid((const uint8_t *)"\xed\xa0\x80", 3));
    CHECK(!ls_key_valid((const uint8_t *)"\xf4\x90\x80\x80", 4));
    CHECK(!ls_key_valid((const uint8_t *)"\xe4\xb8", 2));
    memset(&input, 0, sizeof(input));
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_OK);
    CHECK(output.count == 0);
    input.count = 1;
    input.entries[0].key_len = 1024;
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    CHECK(read16(34) == 1024 && read16(16320) == 0);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_OK);
    CHECK(output.entries[0].key_len == 1024 && !memcmp(output.entries[0].key, zeros, 1024));
    input.count = 2;
    set_key(&input.entries[0], "\xe4\xb8\x80");
    set_key(&input.entries[1], "\xe4\xb8\x81");
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    CHECK(read16(34) == 2 && read16(128) == 0xb8e4);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_OK);
    CHECK(output.entries[0].key[2] == 0x80 && output.entries[1].key[2] == 0x81);
    page[read16(134) + 64] = 0x80; /* Duplicate the first key. */
    seal(page, sizeof(page), 40);
    CHECK(ls_leaf_decode(page, uuid, 204, 3, &owner, &output) == LS_OBJ_CORRUPT);
    /* A common 1023-byte prefix disappears after inserting one earlier key. */
    input.count = 20;
    for (size_t i = 0; i < input.count; ++i) {
        memset(input.entries[i].key, 'x', 1024);
        input.entries[i].key[1023] = (uint8_t)i;
        input.entries[i].key_len = 1024;
    }
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_OK);
    set_key(&input.entries[0], "a");
    CHECK(ls_leaf_encode(page, uuid, 3, &owner, &input) == LS_OBJ_FULL);
}

int main(void)
{
    test_slot();
    test_catalog();
    test_leaf_layout();
    test_leaf_validation();
    test_key_boundaries();
    puts("PASS: 5 format tests (CRC32C and slots, catalog, leaf layout, corruption, keys)");
    return EXIT_SUCCESS;
}
