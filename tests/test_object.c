/* SPDX-License-Identifier: Apache-2.0 */
/* M1 object contract tests. Only a synthetic whole-member simulator is used. */
#include "leafstor/object.h"
#include "object_format.h"
#include "sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __func__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum { RESERVE = 4194304, BLOCK = 4096, TEST_BLOCKS = 64 };
static const uint8_t uuid[16] = {0x12, 0x34, 0x56, 0x78};
static const uint8_t key[] = "logs/2026/a.bin";
static uint8_t original[4097], replacement[8193];

struct session {
    struct sim_device sim;
    struct ls_volume volume;
    struct ls_store *store;
    size_t writes, flushes;
    unsigned calls;
    enum ls_object_status status;
    uint64_t generation_at_callback;
    size_t bytes;
};

static void bind_store(struct session *s, const uint8_t *id)
{
    const struct ls_geometry geometry = {
        .member_bytes = s->sim.member_bytes,
        .logical_sector_bytes = 512,
        .physical_sector_bytes = BLOCK,
        .buffer_alignment = BLOCK,
        .max_transfer_bytes = BLOCK,
        .identity = {0xa1, 0xb2},
        .supports_flush = true,
        .exclusively_owned = true
    };
    struct ls_backend backend = sim_backend(&s->sim);
    CHECK(ls_volume_open(&s->volume, &geometry, geometry.identity, &backend) == LS_OK);
    s->store = ls_store_create(&s->volume, id);
    CHECK(s->store != NULL);
}

static void start(struct session *s, size_t blocks)
{
    memset(s, 0, sizeof(*s));
    CHECK(sim_init(&s->sim, RESERVE + blocks * BLOCK));
    memset(s->sim.durable_bytes, 0xa5, RESERVE);
    sim_crash(&s->sim);
    bind_store(s, uuid);
}

static void close_store(struct session *s)
{
    CHECK(!s->sim.pending);
    CHECK(ls_store_destroy(s->store) == LS_OBJ_OK);
    CHECK(ls_volume_close(&s->volume) == LS_OK);
}

static void stop(struct session *s)
{
    close_store(s);
    CHECK(!memcmp(s->sim.durable_bytes, s->sim.volatile_bytes, RESERVE));
    for (size_t i = 0; i < RESERVE; ++i)
        CHECK(s->sim.durable_bytes[i] == 0xa5);
    sim_destroy(&s->sim);
}

static void done(void *context, enum ls_object_status status, size_t bytes)
{
    struct session *s = context;
    CHECK(++s->calls == 1);
    s->status = status;
    s->bytes = bytes;
    s->generation_at_callback = ls_store_generation(s->store);
}

static enum ls_object_status submit(struct session *s, const struct ls_object_request *r)
{
    s->calls = 0;
    enum ls_object_status rc = ls_object_submit(s->store, r, done, s);
    CHECK(s->calls == 0);
    CHECK(s->sim.pending == (rc == LS_OBJ_OK));
    return rc;
}

static void pump(struct session *s)
{
    struct sim_device *d = &s->sim;
    CHECK(d->pending && s->calls == 0);
    CHECK(d->request.offset >= RESERVE);
    if (d->request.operation == LS_WRITE)
        s->writes++;
    if (d->request.operation == LS_FLUSH)
        s->flushes++;
    /* Blank checks and large objects can exceed the simulator's trace array.
     * Consume each event here and retain the absolute submission counter. */
    d->trace_count = 0;
    CHECK(sim_pump(d));
}

static enum ls_object_status run(struct session *s, struct ls_object_request r)
{
    enum ls_object_status rc = submit(s, &r);
    if (rc != LS_OBJ_OK)
        return rc;
    while (s->sim.pending)
        pump(s);
    CHECK(s->calls == 1);
    if (s->status == LS_OBJ_OK && r.op != LS_OBJ_GET)
        CHECK(s->bytes == (r.op == LS_OBJ_PUT ? r.size : 0));
    return s->status;
}

static void expect(struct session *s, struct ls_object_request r, enum ls_object_status want)
{
    enum ls_object_status got = run(s, r);
    if (got != want) {
        fprintf(stderr, "op %d: expected %s, got %s\n", (int)r.op,
                ls_object_status_string(want), ls_object_status_string(got));
        exit(EXIT_FAILURE);
    }
}

static struct ls_object_request put(const uint8_t *name, size_t len,
                                    const void *body, size_t size)
{
    return (struct ls_object_request){
        .op = LS_OBJ_PUT, .bucket = "lab", .key = name, .key_len = len,
        .body = body, .body_len = size, .size = size
    };
}

static struct ls_object_request get(struct ls_object_request item, void *out, size_t capacity)
{
    return (struct ls_object_request){
        .op = LS_OBJ_GET, .bucket = item.bucket, .key = item.key, .key_len = item.key_len,
        .out = out, .out_capacity = capacity
    };
}

static void verify(struct session *s, struct ls_object_request item)
{
    uint8_t *out = malloc(item.body_len + 1);
    CHECK(out);
    memset(out, 0xcc, item.body_len + 1);
    expect(s, get(item, out, item.body_len), LS_OBJ_OK);
    CHECK(s->bytes == item.body_len);
    CHECK(!s->bytes || !memcmp(out, item.body, s->bytes));
    CHECK(out[item.body_len] == 0xcc);
    free(out);
}

static const struct ls_object_request init = {.op = LS_OBJ_INIT};
static const struct ls_object_request open_volume = {.op = LS_OBJ_OPEN};
static const struct ls_object_request create = {.op = LS_OBJ_CREATE, .bucket = "lab"};

static void restart(struct session *s, uint64_t generation)
{
    size_t writes = s->writes;
    close_store(s);
    sim_crash(&s->sim);
    bind_store(s, uuid);
    expect(s, open_volume, LS_OBJ_OK);
    CHECK(s->writes == writes);
    CHECK(s->generation_at_callback == generation);
}

static void initialize(struct session *s, size_t blocks)
{
    start(s, blocks);
    expect(s, init, LS_OBJ_OK);
    CHECK(s->generation_at_callback == 1);
    const uint8_t *a = s->sim.durable_bytes + RESERVE;
    CHECK(!memcmp(a, "LEAFSTOR", 8) && !memcmp(a, a + BLOCK, BLOCK));
    expect(s, create, LS_OBJ_OK);
    CHECK(s->generation_at_callback == 2);
}

static struct ls_object_request first(void)
{
    return put(key, sizeof(key) - 1, original, sizeof(original));
}

static struct ls_object_request second(void)
{
    return put(key, sizeof(key) - 1, replacement, sizeof(replacement));
}

static void seed(struct session *s)
{
    initialize(s, TEST_BLOCKS);
    const struct ls_object_request item = first();
    CHECK(submit(s, &item) == LS_OBJ_OK);
    /* Generation 2 is in B. Successful publication must replace A between
     * the two flushes and make generation 3 visible before notifying us. */
    unsigned barriers = 0;
    bool slot_written = false;
    while (s->sim.pending) {
        CHECK(ls_store_generation(s->store) == 2);
        struct sim_trace event = s->sim.request;
        if (event.operation == LS_WRITE && event.offset < RESERVE + 4 * BLOCK) {
            CHECK(barriers == 1 && !slot_written && event.offset == RESERVE);
            slot_written = true;
        }
        if (event.operation == LS_FLUSH)
            ++barriers;
        pump(s);
    }
    CHECK(barriers == 2 && slot_written);
    CHECK(s->calls == 1 && s->status == LS_OBJ_OK && s->bytes == sizeof(original));
    CHECK(s->generation_at_callback == 3);
    restart(s, 3);
    verify(s, first());
}

static void test_binding(void)
{
    struct session s;
    uint8_t other[16] = {0x77};
    start(&s, TEST_BLOCKS);
    s.sim.volatile_bytes[s.sim.member_bytes - 1] = 0xff;
    expect(&s, init, LS_OBJ_NOT_EMPTY);
    CHECK(!s.writes);
    stop(&s);

    seed(&s);
    size_t writes = s.writes;
    close_store(&s);
    bind_store(&s, other);
    expect(&s, open_volume, LS_OBJ_IDENTITY);
    close_store(&s);
    bind_store(&s, uuid);
    expect(&s, init, LS_OBJ_NOT_EMPTY);
    CHECK(s.writes == writes);
    restart(&s, 3);
    verify(&s, first());
    stop(&s);
}

static void test_namespace(void)
{
    struct session s;
    static const uint8_t keys[][8] = {
        "a//b", "a/b", "a/../b", "b", "a\0b", "a", "\xc3\xa9", "e\xcc\x81"
    };
    static const size_t lengths[] = {4, 3, 6, 1, 3, 1, 2, 3};
    uint8_t long_key[1025];
    uint8_t short_out[4] = {0};
    struct ls_object_request other = create;
    memset(long_key, 'x', sizeof(long_key));
    initialize(&s, 256);
    expect(&s, create, LS_OBJ_EXISTS);
    other.bucket = "abc";
    expect(&s, other, LS_OBJ_OK);
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i)
        expect(&s, put(keys[i], lengths[i], original + i, 1), LS_OBJ_OK);
    other = put(keys[0], lengths[0], NULL, 0);
    other.bucket = "abc";
    expect(&s, other, LS_OBJ_OK);
    expect(&s, put(long_key, 1024, original, sizeof(original)), LS_OBJ_OK);
    restart(&s, 13);
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i)
        verify(&s, put(keys[i], lengths[i], original + i, 1));
    verify(&s, other);
    verify(&s, put(long_key, 1024, original, sizeof(original)));
    size_t writes = s.writes;
    expect(&s, get(put(long_key, 1023, NULL, 0), short_out, sizeof(short_out)), LS_OBJ_NOT_FOUND);
    expect(&s, put(long_key, 0, NULL, 0), LS_OBJ_INVALID);
    expect(&s, put(long_key, 1025, NULL, 0), LS_OBJ_INVALID);
    expect(&s, put((const uint8_t *)"\xc0\x80", 2, NULL, 0), LS_OBJ_INVALID);
    CHECK(s.writes == writes && ls_store_generation(s.store) == 13);
    stop(&s);
}

static void test_body_and_capacity(void)
{
    struct session s;
    struct ls_object_request r = first();
    uint8_t *large = malloc(LS_VALUE_MAX + 1u);
    CHECK(large);
    for (size_t i = 0; i <= LS_VALUE_MAX; ++i)
        large[i] = (uint8_t)(i % 251);
    seed(&s);
    size_t writes = s.writes;
    r.size--;
    expect(&s, r, LS_OBJ_LENGTH);
    r.size += 2;
    expect(&s, r, LS_OBJ_LENGTH);
    expect(&s, get(first(), large, sizeof(original) - 1), LS_OBJ_LENGTH);
    expect(&s, put(key, sizeof(key) - 1, large, LS_VALUE_MAX + 1u), LS_OBJ_TOO_LARGE);
    CHECK(s.writes == writes);
    r = put(key, sizeof(key) - 1, large, LS_VALUE_MAX);
    expect(&s, r, LS_OBJ_NO_SPACE);
    restart(&s, 3);
    verify(&s, first());
    stop(&s);

    initialize(&s, 320);
    expect(&s, r, LS_OBJ_OK);
    restart(&s, 3);
    verify(&s, r);
    stop(&s);
    free(large);
}

static void test_directory_limits(void)
{
    struct session s;
    uint8_t name[1024];
    memset(name, 'q', sizeof(name));
    initialize(&s, 256);
    /* Distinct first bytes force a zero prefix. Each entry costs 1092 bytes. */
    for (uint8_t i = 0; i < 14; ++i) {
        name[0] = (uint8_t)('a' + i);
        expect(&s, put(name, sizeof(name), NULL, 0), LS_OBJ_OK);
    }
    name[0] = 'o';
    expect(&s, put(name, sizeof(name), NULL, 0), LS_OBJ_FULL);
    restart(&s, 16);
    name[0] = 'n';
    verify(&s, put(name, sizeof(name), NULL, 0));
    stop(&s);

    initialize(&s, 1100);
    struct ls_object_request bucket = create;
    char label[8];
    bucket.bucket = label;
    for (unsigned i = 0; i < 127; ++i) {
        CHECK(snprintf(label, sizeof(label), "b%03u", i) == 4);
        expect(&s, bucket, LS_OBJ_OK);
    }
    expect(&s, bucket, LS_OBJ_EXISTS);
    bucket.bucket = "overflow";
    expect(&s, bucket, LS_OBJ_FULL);
    restart(&s, 129);
    stop(&s);
}

/* Independent v1 walk for this one-bucket, one-key fixture. Use volume LBAs
 * here and member byte offsets at the simulator boundary. */
static size_t little(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    while (n)
        v = (v << 8) | p[--n];
    CHECK(v <= SIZE_MAX);
    return (size_t)v;
}

struct graph {
    bool used[TEST_BLOCKS];
    size_t catalog, data;
};

static void mark(struct graph *graph, size_t start_lba, size_t blocks)
{
    CHECK(start_lba >= 4 && start_lba < TEST_BLOCKS && blocks <= TEST_BLOCKS - start_lba);
    for (size_t i = 0; i < blocks; ++i) {
        CHECK(!graph->used[start_lba + i]);
        graph->used[start_lba + i] = true;
    }
}

static void walk(struct graph *graph, const uint8_t *image, unsigned slot, size_t generation)
{
    const uint8_t *base = image + RESERVE;
    const uint8_t *anchor = base + slot * BLOCK;
    CHECK(!memcmp(anchor, "LEAFSTOR", 8) && !memcmp(anchor + 16, uuid, sizeof(uuid)));
    CHECK(little(anchor + 40, 8) == generation);
    graph->catalog = little(anchor + 48, 8);
    CHECK(graph->catalog % 4 == 0);
    mark(graph, graph->catalog, 4);
    const uint8_t *catalog = base + graph->catalog * BLOCK;
    CHECK(catalog[6] == 1 && little(catalog + 32, 2) == 1);
    CHECK(catalog[144] == 3 && !memcmp(catalog + 145, "lab", 3));
    size_t root = little(catalog + 136, 8);
    CHECK(root % 4 == 0);
    mark(graph, root, 4);
    const uint8_t *leaf = base + root * BLOCK;
    CHECK(leaf[6] == 3 && little(leaf + 24, 8) == 1);
    if (generation == 2) {
        CHECK(!little(leaf + 32, 2));
        return;
    }
    CHECK(little(leaf + 32, 2) == 1 && little(leaf + 34, 2) == sizeof(key) - 1);
    CHECK(!memcmp(leaf + 128, key, sizeof(key) - 1));
    size_t cell = little(leaf + 128 + sizeof(key) - 1, 2);
    CHECK(cell <= 16384 - 64 && leaf[cell + 2] == 1);
    struct ls_object_request item = generation == 3 ? first() : second();
    CHECK(little(leaf + cell + 8, 8) == item.size);
    graph->data = little(leaf + cell + 40, 8);
    size_t blocks = (item.body_len + BLOCK - 1) / BLOCK;
    mark(graph, graph->data, blocks);
    const uint8_t *data = base + graph->data * BLOCK;
    CHECK(!memcmp(data, item.body, item.body_len));
    for (size_t i = item.body_len; i < blocks * BLOCK; ++i)
        CHECK(!data[i]);
}

/* Reconstruct a separate instance from the specified crash bytes. Neither
 * the old request nor any allocator, cached page or callback is reused. */
static void recover(const uint8_t *image, size_t generation, bool degraded)
{
    struct session s;
    struct graph graph = {0};
    walk(&graph, image, 0, 3);
    if (!degraded)
        walk(&graph, image, 1, generation == 3 ? 2 : 4);
    start(&s, TEST_BLOCKS);
    memcpy(s.sim.durable_bytes, image, s.sim.member_bytes);
    sim_crash(&s.sim);
    expect(&s, open_volume, LS_OBJ_OK);
    CHECK(ls_store_generation(s.store) == generation);
    CHECK(ls_store_read_only(s.store) == degraded);
    verify(&s, generation == 3 ? first() : second());
    if (degraded)
        expect(&s, second(), LS_OBJ_READ_ONLY);
    CHECK(!s.writes);
    stop(&s);
}

struct cuts {
    size_t stabilize, first_flush, slot, second_flush;
};

/* Interpose exactly between flush persistence and the block completion, so
 * C03 does not accidentally check the same instant as C04. */
static void hold_flush(void *context, enum ls_status status, uint64_t bytes)
{
    bool *held = context;
    CHECK(status == LS_OK && bytes == 0 && !*held);
    *held = true;
}

static void test_interruptions(struct cuts *cuts)
{
    struct session s;
    seed(&s);
    struct sim_device *d = &s.sim;
    struct graph prior = {0};
    walk(&prior, d->durable_bytes, 1, 2);
    walk(&prior, d->durable_bytes, 0, 3);
    const struct ls_object_request update = second();
    size_t begin = d->submissions;
    CHECK(submit(&s, &update) == LS_OBJ_OK);
    CHECK(ls_object_submit(s.store, &update, done, &s) == LS_OBJ_BUSY);
    CHECK(ls_store_destroy(s.store) == LS_OBJ_BUSY);

    /* Only the first mutation after OPEN must stabilize the roots. */
    while (d->pending && d->request.operation == LS_READ)
        pump(&s);
    CHECK(d->pending && d->request.operation == LS_FLUSH);
    cuts->stabilize = d->submissions - begin;
    pump(&s);
    CHECK(d->pending && d->request.operation == LS_WRITE);

    /* C01. Persist every completed write up to each individual 4 KiB cut.
     * Even if none are lost, the old version must still be authoritative. */
    size_t payload_and_pages = 0;
    while (d->request.operation != LS_FLUSH) {
        CHECK(!s.calls && ls_store_generation(s.store) == 3);
        if (d->request.operation == LS_WRITE) {
            CHECK(d->request.offset >= RESERVE && d->request.length == BLOCK);
            size_t lba = (size_t)((d->request.offset - RESERVE) / BLOCK);
            mark(&prior, lba, 1);
            ++payload_and_pages;
            pump(&s);
            recover(d->volatile_bytes, 3, false);
        } else {
            pump(&s);
        }
        CHECK(d->pending);
    }
    CHECK(payload_and_pages == 3 + 4 + 4);
    cuts->first_flush = d->submissions - begin;
    pump(&s);
    CHECK(d->pending && d->request.operation == LS_WRITE);
    CHECK(d->request.offset == RESERVE + BLOCK && d->request.length == BLOCK);
    CHECK(!s.calls && ls_store_generation(s.store) == 3);
    cuts->slot = d->submissions - begin;
    recover(d->durable_bytes, 3, false);
    pump(&s);
    CHECK(d->pending && d->request.operation == LS_FLUSH);
    CHECK(!s.calls && ls_store_generation(s.store) == 3);
    cuts->second_flush = d->submissions - begin;

    /* C02. Lose the whole slot, persist all of it, or tear it after the
     * generation field, leaving its old checksum and the other slot intact. */
    recover(d->durable_bytes, 3, false);
    recover(d->volatile_bytes, 4, false);
    uint8_t *torn = malloc(d->member_bytes);
    CHECK(torn);
    memcpy(torn, d->durable_bytes, d->member_bytes);
    memcpy(torn + RESERVE + BLOCK, d->volatile_bytes + RESERVE + BLOCK, 48);
    recover(torn, 3, true);
    free(torn);

    /* C03. A durable replacement survives without an observed response. */
    ls_backend_completion resume = d->completion;
    void *resume_context = d->completion_context;
    bool held = false;
    d->completion = hold_flush;
    d->completion_context = &held;
    pump(&s);
    CHECK(held && !s.calls && ls_store_generation(s.store) == 3);
    recover(d->durable_bytes, 4, false);
    resume(resume_context, LS_OK, 0);
    CHECK(s.calls == 1 && s.status == LS_OBJ_OK && s.bytes == sizeof(replacement));
    CHECK(s.generation_at_callback == 4);

    /* C04. Reopen twice immediately after success. */
    for (unsigned i = 0; i < 2; ++i) {
        restart(&s, 4);
        verify(&s, second());
    }
    stop(&s);
}

static void test_failures(struct cuts cuts)
{
    /* Replay the exact submission positions measured on the successful PUT.
     * For a failed flush, select how many member bytes survive from the front. */
    const struct {
        size_t submission;
        enum sim_fault fault;
        uint64_t retained;
        enum ls_object_status status;
        size_t generation;
        bool degraded;
    } trials[] = {
        {cuts.first_flush, SIM_FAULT_FLUSH_PREFIX, UINT64_MAX, LS_OBJ_IO, 3, false},
        {cuts.slot, SIM_FAULT_IO, 0, LS_OBJ_UNKNOWN, 3, false},
        {cuts.second_flush, SIM_FAULT_FLUSH_PREFIX, 0, LS_OBJ_UNKNOWN, 3, false},
        {cuts.second_flush, SIM_FAULT_FLUSH_PREFIX, RESERVE + BLOCK + 48, LS_OBJ_UNKNOWN, 3, true},
        {cuts.second_flush, SIM_FAULT_FLUSH_PREFIX, UINT64_MAX, LS_OBJ_UNKNOWN, 4, false}
    };
    for (size_t i = 0; i < sizeof(trials) / sizeof(trials[0]); ++i) {
        struct session s;
        seed(&s);
        sim_fault_at(&s.sim, s.sim.submissions + trials[i].submission,
                     trials[i].fault, trials[i].retained);
        expect(&s, second(), trials[i].status);
        CHECK(s.calls == 1 && s.sim.submissions == s.sim.fault_submission);
        CHECK(s.volume.state == LS_VOLUME_FENCED);
        const struct ls_object_request retry = second();
        CHECK(submit(&s, &retry) != LS_OBJ_OK);
        recover(s.sim.durable_bytes, trials[i].generation, trials[i].degraded);
        if (i == 0) {
            /* The first flush persisted all private runs, but no slot refers
             * to them. First-fit must recover those blocks for the next PUT. */
            size_t abandoned = 4;
            const uint8_t *base = s.sim.durable_bytes + RESERVE;
            while (abandoned <= TEST_BLOCKS - 3 &&
                   memcmp(base + abandoned * BLOCK, replacement, sizeof(replacement)))
                ++abandoned;
            CHECK(abandoned <= TEST_BLOCKS - 3);
            restart(&s, 3);
            expect(&s, second(), LS_OBJ_OK);
            struct graph committed = {0};
            walk(&committed, s.sim.durable_bytes, 1, 4);
            CHECK(committed.data == abandoned);
            restart(&s, 4);
            verify(&s, second());
        }
        stop(&s);
    }
}

static void test_warm_reopen(struct cuts cuts)
{
    uint8_t third[8193];
    memset(third, 0x55, sizeof(third));
    const struct ls_object_request update = put(key, sizeof(key) - 1, third, sizeof(third));
    for (unsigned trial = 0; trial < 2; ++trial) {
        struct session s;
        seed(&s);
        struct sim_device *d = &s.sim;
        sim_fault_at(d, d->submissions + cuts.second_flush, SIM_FAULT_FLUSH_PREFIX, 0);
        expect(&s, second(), LS_OBJ_UNKNOWN);
        close_store(&s);

        /* Process restart without cache loss. Slot B is still generation 2
         * on media but appears to be generation 4 to the new writer. */
        const uint8_t *media = d->durable_bytes + RESERVE;
        CHECK(little(media + BLOCK + 40, 8) == 2);
        CHECK(little(d->volatile_bytes + RESERVE + BLOCK + 40, 8) == 4);
        size_t catalog = little(media + BLOCK + 48, 8);
        CHECK(catalog < TEST_BLOCKS && little(media + catalog * BLOCK + 136, 8) == 8);
        size_t writes = s.writes, flushes = s.flushes;
        bind_store(&s, uuid);
        expect(&s, open_volume, LS_OBJ_OK);
        CHECK(s.generation_at_callback == 4 && !ls_store_read_only(s.store));
        verify(&s, second());
        CHECK(s.writes == writes && s.flushes == flushes);
        if (trial == 1) {
            sim_fault_at(d, d->submissions + cuts.stabilize, SIM_FAULT_FLUSH_PREFIX, 0);
            expect(&s, update, LS_OBJ_IO);
            CHECK(s.writes == writes && s.flushes == flushes + 1);
            CHECK(s.calls == 1 && !s.bytes && s.volume.state == LS_VOLUME_FENCED);
            recover(d->durable_bytes, 3, false);
        } else {
            CHECK(submit(&s, &update) == LS_OBJ_OK);
            while (d->pending && d->request.operation == LS_READ)
                pump(&s);
            CHECK(d->pending && d->request.operation == LS_FLUSH);
            pump(&s);
            /* First-fit reuses LBAs 7-9. Persist only the second write,
             * which destroys the old B2 leaf at LBA 8, then model power loss. */
            for (size_t lba = 7; lba <= 8; ++lba) {
                CHECK(d->pending && d->request.operation == LS_WRITE);
                CHECK(d->request.offset == RESERVE + lba * BLOCK);
                pump(&s);
            }
            CHECK(!s.calls && ls_store_generation(s.store) == 4);
            memcpy(d->durable_bytes + RESERVE + 8 * BLOCK,
                   d->volatile_bytes + RESERVE + 8 * BLOCK, BLOCK);
            CHECK(!memcmp(media + 8 * BLOCK, third + BLOCK, BLOCK));
            recover(d->durable_bytes, 4, false);
            /* Drain the original branch after checking its crash snapshot. */
            while (d->pending)
                pump(&s);
            CHECK(s.calls == 1 && s.status == LS_OBJ_OK && s.generation_at_callback == 5);
            CHECK(s.flushes == flushes + 3);
        }
        stop(&s);
    }
}

static void test_corruption(void)
{
    struct session s;
    struct graph g = {0};
    seed(&s);
    walk(&g, s.sim.durable_bytes, 0, 3);
    uint8_t *volume = s.sim.durable_bytes + RESERVE;
    volume[g.data * BLOCK + BLOCK] ^= 1;
    restart(&s, 3);
    uint8_t out[sizeof(original)];
    memset(out, 0xd2, sizeof(out));
    expect(&s, get(first(), out, sizeof(out)), LS_OBJ_CORRUPT);
    for (size_t i = 0; i < sizeof(out); ++i)
        CHECK(out[i] == 0xd2);
    volume[g.data * BLOCK + BLOCK] ^= 1;

    /* C05. Keep the slot's own checksum valid and damage its catalog.
     * Recovery cannot silently select the old empty bucket. */
    size_t writes = s.writes;
    close_store(&s);
    volume[g.catalog * BLOCK + 128] ^= 1;
    sim_crash(&s.sim);
    bind_store(&s, uuid);
    expect(&s, open_volume, LS_OBJ_CORRUPT);
    close_store(&s);
    volume[g.catalog * BLOCK + 128] ^= 1;
    volume[68] ^= 1;
    volume[BLOCK + 68] ^= 1;
    sim_crash(&s.sim);
    bind_store(&s, uuid);
    expect(&s, open_volume, LS_OBJ_CORRUPT);
    CHECK(s.writes == writes);
    stop(&s);
}

static void reseal(uint8_t *buf, size_t bytes, size_t pos)
{
    memset(buf + pos, 0, 4);
    uint32_t crc = ls_crc32c(buf, bytes);
    for (unsigned i = 0; i < 4; ++i)
        buf[pos + i] = (uint8_t)(crc >> (8 * i));
}

static void test_metadata_ownership(void)
{
    struct session s;
    struct graph graph = {0};
    seed(&s);
    walk(&graph, s.sim.durable_bytes, 0, 3);
    uint8_t *base = s.sim.durable_bytes + RESERVE;
    size_t writes = s.writes;
    size_t root = little(base + graph.catalog * BLOCK + 136, 8);
    uint8_t *leaf = base + root * BLOCK;
    size_t cell = little(leaf + 128 + sizeof(key) - 1, 2);
    uint8_t output[sizeof(original)];
    struct ls_object_request another = create;
    another.bucket = "other";

    /* After OPEN, a damaged leaf must prevent even unrelated publication. */
    s.sim.volatile_bytes[RESERVE + root * BLOCK + 128] ^= 1;
    expect(&s, get(first(), output, sizeof(output)), LS_OBJ_CORRUPT);
    expect(&s, another, LS_OBJ_CLOSED);
    CHECK(s.writes == writes);
    restart(&s, 3);
    verify(&s, first());
    close_store(&s);

    /* A valid leaf CRC must not authorize a reference into the older catalog. */
    size_t old_catalog = little(base + BLOCK + 48, 8);
    CHECK(old_catalog < TEST_BLOCKS);
    leaf[cell + 40] = (uint8_t)old_catalog;
    reseal(leaf, LS_PAGE_BYTES, 40);
    sim_crash(&s.sim);
    bind_store(&s, uuid);
    expect(&s, open_volume, LS_OBJ_CORRUPT);
    close_store(&s);
    leaf[cell + 40] = (uint8_t)graph.data;
    reseal(leaf, LS_PAGE_BYTES, 40);

    /* Reject conflicting equal generations and a gap between valid slots. */
    for (unsigned i = 0; i < 2; ++i) {
        base[40] = i == 0 ? 2 : 4;
        reseal(base, BLOCK, 68);
        sim_crash(&s.sim);
        bind_store(&s, uuid);
        expect(&s, open_volume, LS_OBJ_CORRUPT);
        close_store(&s);
    }
    base[40] = 3;
    reseal(base, BLOCK, 68);
    sim_crash(&s.sim);
    bind_store(&s, uuid);
    expect(&s, open_volume, LS_OBJ_OK);
    verify(&s, first());
    CHECK(s.writes == writes);
    stop(&s);
}

int main(void)
{
    for (size_t i = 0; i < sizeof(original); ++i)
        original[i] = (uint8_t)(i % 251);
    for (size_t i = 0; i < sizeof(replacement); ++i)
        replacement[i] = (uint8_t)(255 - i % 251);

    struct cuts cuts = {0};
    test_binding();
    puts("PASS: explicit blank initialization, UUID check and reopen");
    test_namespace();
    puts("PASS: UTF-8 byte keys, bucket isolation, empty value and exact lookup");
    test_body_and_capacity();
    puts("PASS: length mismatch, output capacity, space and 1 MiB limit");
    test_directory_limits();
    puts("PASS: full leaf and catalog preserve previous generation");
    test_interruptions(&cuts);
    puts("PASS: C01-C04 replacement cuts, torn slot, publication and repeated reopen");
    test_failures(cuts);
    puts("PASS: first flush, slot I/O and three uncertain final flush outcomes");
    test_warm_reopen(cuts);
    puts("PASS: warm reopen stabilizes cached slots before reuse or stops on flush failure");
    test_corruption();
    puts("PASS: damaged payload, bad referenced catalog and two invalid slots");
    test_metadata_ownership();
    puts("PASS: damaged live leaf, cross-slot overlap and generation conflicts");
    puts("9 deterministic object tests passed (simulator only).");
    return EXIT_SUCCESS;
}
