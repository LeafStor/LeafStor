/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "bench_files.h"
#include "bench_image.h"
#include "leafstor/object.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_KEYS 160u
#define MAX_SAMPLES 4096u
#define PATH_BYTES 4096u

struct config {
    bool leaf, random_keys;
    size_t size, keys, warmup, samples;
    uint64_t seed, image_bytes;
    struct bench_identity identity;
    uint8_t uuid[LS_UUID_BYTES];
};
struct counters {
    uint64_t reads, writes, read_bytes, write_bytes, flushes, renames;
    uint64_t xattr_calls, xattr_read_bytes, xattr_write_bytes;
};
struct proc_io { uint64_t read_bytes, write_bytes, cancelled_write_bytes; };
struct harness {
    struct config cfg;
    struct bench_image image;
    struct bench_files files;
    struct ls_volume volume;
    struct ls_store *store;
    bool done;
    enum ls_object_status result;
    size_t result_bytes;
};

static void fail(const char *what)
{
    fprintf(stderr, "%s: %s\n", what, strerror(errno));
    exit(EXIT_FAILURE);
}
static void require(bool value, const char *what)
{
    if (!value) { fprintf(stderr, "invariant failed: %s\n", what); exit(EXIT_FAILURE); }
}
static uint64_t number(const char *s)
{
    char *end = NULL;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 10);
    require(errno == 0 && end != s && *end == '\0' && *s != '-', "integer argument");
    return (uint64_t)n;
}
static void path_join(char *out, const char *dir, const char *name)
{
    int n = snprintf(out, PATH_BYTES, "%s/%s", dir, name);
    require(n >= 0 && (size_t)n < PATH_BYTES, "fixture path length");
}
static uint64_t ticks(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t) != 0) fail("clock_gettime");
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static uint64_t random_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *state = x;
    return x * UINT64_C(2685821657736338717);
}
static void payload(uint8_t *out, size_t len, uint64_t seed, size_t key, uint64_t version)
{
    uint64_t x = seed ^ ((uint64_t)key + 1u) * UINT64_C(0x9e3779b97f4a7c15) ^
                 (version + 1u) * UINT64_C(0xd1b54a32d192ed03);
    if (x == 0) x = 1;
    for (size_t i = 0; i < len;) {
        uint64_t v = random_next(&x);
        for (unsigned int j = 0; j < 8 && i < len; ++j, ++i) {
            out[i] = (uint8_t)v; v >>= 8;
        }
    }
}
static size_t make_key(uint8_t *out, const struct config *cfg, size_t index)
{
    if (!cfg->random_keys) {
        int n = snprintf((char *)out, 101, "logs/2026/key-%08zu.bin", index);
        require(n > 0 && n <= 100, "prefix key");
        return (size_t)n;
    }
    static const char hex[] = "0123456789abcdef";
    uint64_t state = cfg->seed ^ ((uint64_t)index + 1u) * UINT64_C(0xd1b54a32d192ed03);
    if (state == 0) state = 1;
    for (size_t i = 0; i < 64; ++i) out[i] = (uint8_t)hex[random_next(&state) & 15u];
    /* A fixed suffix makes uniqueness independent of the random generator. */
    int n = snprintf((char *)out + 64, 37, "-%08zu", index);
    require(n == 9, "random key suffix");
    return 73;
}
static void completion(void *context, enum ls_object_status status, size_t bytes)
{
    struct harness *h = context;
    require(!h->done, "one object completion");
    h->result = status; h->result_bytes = bytes; h->done = true;
}
static enum ls_object_status submit(struct harness *h, const struct ls_object_request *request)
{
    h->done = false; h->result_bytes = 0;
    enum ls_object_status result = ls_object_submit(h->store, request, completion, h);
    if (result != LS_OBJ_OK) return result;
    while (!h->done) require(bench_image_poll(&h->image), "accepted request makes progress");
    return h->result;
}
static void object_ok(enum ls_object_status result, const char *what)
{
    if (result != LS_OBJ_OK) {
        fprintf(stderr, "%s: %s\n", what, ls_object_status_string(result));
        exit(EXIT_FAILURE);
    }
}
static void put(struct harness *h, const uint8_t *key, size_t key_len, const uint8_t *body)
{
    if (h->cfg.leaf) {
        struct ls_object_request q = {.op = LS_OBJ_PUT, .bucket = "lab", .key = key,
            .key_len = key_len, .body = body, .body_len = h->cfg.size, .size = h->cfg.size};
        object_ok(submit(h, &q), "PUT");
        require(h->result_bytes == h->cfg.size, "PUT byte count");
    } else if (bench_files_put(&h->files, key, key_len, body, h->cfg.size) != 0) fail("file PUT");
}
static void get(struct harness *h, const uint8_t *key, size_t key_len, uint8_t *out)
{
    if (h->cfg.leaf) {
        struct ls_object_request q = {.op = LS_OBJ_GET, .bucket = "lab", .key = key,
            .key_len = key_len, .out = out, .out_capacity = h->cfg.size};
        object_ok(submit(h, &q), "GET");
        require(h->result_bytes == h->cfg.size, "GET byte count");
    } else {
        size_t got = 0;
        if (bench_files_get(&h->files, key, key_len, out, h->cfg.size, &got) != 0) fail("file GET");
        require(got == h->cfg.size, "file GET byte count");
    }
}
static void open_harness(struct harness *h, const char *dir, bool create)
{
    char path[PATH_BYTES];
    if (h->cfg.leaf) {
        path_join(path, dir, "member.img");
        if (create) {
            if (bench_image_create(&h->image, path, h->cfg.image_bytes, &h->cfg.identity) != 0)
                fail("create image");
            memcpy(h->cfg.uuid, h->cfg.identity.member, sizeof(h->cfg.uuid));
            h->cfg.uuid[0] ^= 0x5a;
        } else if (bench_image_open(&h->image, path, &h->cfg.identity) != 0) fail("open image");
        require(bench_image_bind(&h->image, &h->volume) == LS_OK, "bind image");
        h->store = ls_store_create(&h->volume, h->cfg.uuid);
        require(h->store != NULL, "create store");
        struct ls_object_request q = {.op = create ? LS_OBJ_INIT : LS_OBJ_OPEN};
        object_ok(submit(h, &q), create ? "INIT" : "OPEN");
        if (create) {
            q.op = LS_OBJ_CREATE; q.bucket = "lab";
            object_ok(submit(h, &q), "CREATE");
        }
    } else {
        path_join(path, dir, "objects");
        if (create && mkdir(path, 0700) != 0) fail("create object directory");
        if (bench_files_open(&h->files, path) != 0) fail("open object directory");
    }
    if (create) {
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) fail("open fixture directory");
        require(fsync(fd) == 0 && close(fd) == 0, "persist fixture entries before timing");
    }
}
static void close_harness(struct harness *h)
{
    if (h->cfg.leaf) {
        require(bench_image_verify_reserve(&h->image) == 0, "reserve unchanged");
        object_ok(ls_store_destroy(h->store), "destroy store");
        require(ls_volume_close(&h->volume) == LS_OK, "close volume");
        if (bench_image_close(&h->image) != 0) fail("close image");
    } else if (bench_files_close(&h->files) != 0) fail("close files");
}
static void reset_stats(struct harness *h)
{
    if (h->cfg.leaf) bench_image_reset_stats(&h->image);
    else bench_files_reset_stats(&h->files);
}
static struct counters counters(const struct harness *h)
{
    struct counters s = {0};
    if (h->cfg.leaf) {
        s.reads = h->image.stats.read_calls; s.writes = h->image.stats.write_calls;
        s.read_bytes = h->image.stats.read_bytes; s.write_bytes = h->image.stats.write_bytes;
        s.flushes = h->image.stats.flushes;
    } else {
        s.reads = h->files.stats.read_calls; s.writes = h->files.stats.write_calls;
        s.read_bytes = h->files.stats.read_bytes; s.write_bytes = h->files.stats.write_bytes;
        s.flushes = h->files.stats.flushes; s.renames = h->files.stats.renames;
        s.xattr_calls = h->files.stats.xattr_calls;
        s.xattr_read_bytes = h->files.stats.xattr_read_bytes;
        s.xattr_write_bytes = h->files.stats.xattr_write_bytes;
    }
    return s;
}
static struct proc_io proc_io(void)
{
    struct proc_io out = {0};
    FILE *f = fopen("/proc/self/io", "r");
    if (f == NULL) fail("/proc/self/io");
    char key[64]; uint64_t value;
    while (fscanf(f, "%63s %" SCNu64, key, &value) == 2) {
        if (strcmp(key, "read_bytes:") == 0) out.read_bytes = value;
        else if (strcmp(key, "write_bytes:") == 0) out.write_bytes = value;
        else if (strcmp(key, "cancelled_write_bytes:") == 0) out.cancelled_write_bytes = value;
    }
    require(fclose(f) == 0, "close proc io");
    return out;
}
static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void emit_phase(struct harness *h, const char *phase, uint64_t *latencies,
                       uint64_t cpu_ns, struct proc_io before, struct proc_io after)
{
    size_t n = h->cfg.samples;
    uint64_t wall_ns = 0;
    for (size_t i = 0; i < n; ++i) wall_ns += latencies[i];
    qsort(latencies, n, sizeof(*latencies), compare_u64);
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) != 0) fail("getrusage");
    struct counters s = counters(h);
    printf("{\"type\":\"phase\",\"backend\":\"%s\",\"phase\":\"%s\","
           "\"size\":%zu,\"keys\":%zu,\"key_style\":\"%s\",\"seed\":%" PRIu64 ","
           "\"samples\":%zu,\"wall_ns\":%" PRIu64 ",\"cpu_ns\":%" PRIu64 ","
           "\"p50_ns\":%" PRIu64 ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64 ","
           "\"min_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ",\"peak_rss_kib\":%ld,"
           "\"read_calls\":%" PRIu64 ",\"write_calls\":%" PRIu64 ","
           "\"read_bytes\":%" PRIu64 ",\"write_bytes\":%" PRIu64 ",\"flushes\":%" PRIu64 ","
           "\"renames\":%" PRIu64 ",\"xattr_calls\":%" PRIu64 ","
           "\"xattr_read_bytes\":%" PRIu64 ",\"xattr_write_bytes\":%" PRIu64 ","
           "\"process_read_bytes\":%" PRIu64 ",\"process_write_bytes\":%" PRIu64 ","
           "\"process_cancelled_write_bytes\":%" PRIu64 "}\n",
           h->cfg.leaf ? "leaf" : "files", phase, h->cfg.size, h->cfg.keys,
           h->cfg.random_keys ? "random" : "prefix", h->cfg.seed, n, wall_ns, cpu_ns,
           latencies[(n - 1u) / 2u], latencies[(95u * n + 99u) / 100u - 1u],
           latencies[(99u * n + 99u) / 100u - 1u], latencies[0], latencies[n - 1u],
           usage.ru_maxrss, s.reads, s.writes, s.read_bytes, s.write_bytes, s.flushes,
           s.renames, s.xattr_calls, s.xattr_read_bytes, s.xattr_write_bytes,
           after.read_bytes - before.read_bytes, after.write_bytes - before.write_bytes,
           after.cancelled_write_bytes - before.cancelled_write_bytes);
}
static void save_state(const struct config *cfg, const char *dir, const uint64_t *versions)
{
    char path[PATH_BYTES]; path_join(path, dir, "expected.txt");
    FILE *f = fopen(path, "wx");
    if (f == NULL) fail("create expected fixture");
    fprintf(f, "LEAFSTOR-COST-1 %u %u %zu %zu %zu %zu %" PRIu64 " %" PRIu64 "\n",
            cfg->leaf ? 1u : 0u, cfg->random_keys ? 1u : 0u,
            cfg->size, cfg->keys, cfg->warmup, cfg->samples, cfg->seed, cfg->image_bytes);
    fprintf(f, "%" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
            cfg->identity.device, cfg->identity.inode, cfg->identity.bytes);
    for (size_t i = 0; i < LS_IDENTITY_BYTES; ++i) fprintf(f, "%02x", cfg->identity.member[i]);
    fputc('\n', f);
    for (size_t i = 0; i < LS_UUID_BYTES; ++i) fprintf(f, "%02x", cfg->uuid[i]);
    fputc('\n', f);
    for (size_t i = 0; i < cfg->keys; ++i) fprintf(f, "%" PRIu64 "\n", versions[i]);
    require(fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0, "save expected fixture");
}
static void read_state(struct config *cfg, const char *dir, uint64_t *versions)
{
    char path[PATH_BYTES], magic[32]; path_join(path, dir, "expected.txt");
    FILE *f = fopen(path, "r");
    if (f == NULL) fail("open expected fixture");
    unsigned int leaf = 0, random = 0;
    require(fscanf(f, "%31s %u %u %zu %zu %zu %zu %" SCNu64 " %" SCNu64,
                   magic, &leaf, &random, &cfg->size, &cfg->keys, &cfg->warmup,
                   &cfg->samples, &cfg->seed, &cfg->image_bytes) == 9 &&
            strcmp(magic, "LEAFSTOR-COST-1") == 0 && leaf <= 1 && random <= 1 &&
            cfg->size <= LS_VALUE_MAX && cfg->keys > 0 && cfg->keys <= MAX_KEYS,
            "fixture header");
    cfg->leaf = leaf != 0; cfg->random_keys = random != 0;
    require(fscanf(f, "%" SCNu64 " %" SCNu64 " %" SCNu64,
                   &cfg->identity.device, &cfg->identity.inode, &cfg->identity.bytes) == 3,
            "fixture identity");
    for (size_t i = 0; i < LS_IDENTITY_BYTES; ++i) {
        unsigned int v; require(fscanf(f, "%2x", &v) == 1, "member identity");
        cfg->identity.member[i] = (uint8_t)v;
    }
    for (size_t i = 0; i < LS_UUID_BYTES; ++i) {
        unsigned int v; require(fscanf(f, "%2x", &v) == 1, "volume identity");
        cfg->uuid[i] = (uint8_t)v;
    }
    for (size_t i = 0; i < cfg->keys; ++i)
        require(fscanf(f, "%" SCNu64, &versions[i]) == 1, "fixture version");
    require(fclose(f) == 0, "close fixture");
}
static void verify_all(struct harness *h, const uint64_t *versions, uint8_t *expected, uint8_t *out)
{
    for (size_t k = 0; k < h->cfg.keys; ++k) {
        uint8_t key[101]; size_t key_len = make_key(key, &h->cfg, k);
        payload(expected, h->cfg.size, h->cfg.seed, k, versions[k]);
        memset(out, 0xa5, h->cfg.size);
        get(h, key, key_len, out);
        require(memcmp(expected, out, h->cfg.size) == 0, "verified object bytes");
    }
}
static void run(struct harness *h, const char *dir)
{
    size_t bytes = h->cfg.size == 0 ? 1 : h->cfg.size;
    uint8_t *body = malloc(bytes), *out = malloc(bytes);
    uint64_t versions[MAX_KEYS] = {0}, latencies[MAX_SAMPLES];
    require(body != NULL && out != NULL, "payload buffers");
    open_harness(h, dir, true);
    for (size_t k = 0; k < h->cfg.keys; ++k) {
        uint8_t key[101]; size_t key_len = make_key(key, &h->cfg, k);
        payload(body, h->cfg.size, h->cfg.seed, k, versions[k]);
        put(h, key, key_len, body);
    }
    uint64_t random = h->cfg.seed;
    for (size_t i = 0; i < h->cfg.warmup; ++i) {
        size_t k = (size_t)(random_next(&random) % h->cfg.keys);
        uint8_t key[101]; size_t key_len = make_key(key, &h->cfg, k);
        ++versions[k]; payload(body, h->cfg.size, h->cfg.seed, k, versions[k]);
        put(h, key, key_len, body);
    }
    char path[PATH_BYTES]; path_join(path, dir, "latencies.csv");
    FILE *raw = fopen(path, "wx");
    if (raw == NULL) fail("create raw latencies");
    fputs("phase,index,latency_ns\n", raw);
    require(fflush(raw) == 0, "flush raw header");
    for (unsigned int phase = 0; phase < 2; ++phase) {
        if (phase == 1) verify_all(h, versions, body, out); /* recorded full GET warm-up */
        reset_stats(h);
        struct proc_io before = proc_io();
        uint64_t cpu = 0;
        for (size_t i = 0; i < h->cfg.samples; ++i) {
            size_t k = (size_t)(random_next(&random) % h->cfg.keys);
            uint8_t key[101]; size_t key_len = make_key(key, &h->cfg, k);
            if (phase == 0) ++versions[k];
            payload(body, h->cfg.size, h->cfg.seed, k, versions[k]);
            uint64_t start = ticks(CLOCK_MONOTONIC), cstart = ticks(CLOCK_PROCESS_CPUTIME_ID);
            if (phase == 0) put(h, key, key_len, body); else get(h, key, key_len, out);
            uint64_t cend = ticks(CLOCK_PROCESS_CPUTIME_ID), end = ticks(CLOCK_MONOTONIC);
            latencies[i] = end - start; cpu += cend - cstart;
            if (phase == 1) require(memcmp(body, out, h->cfg.size) == 0, "timed GET bytes");
        }
        struct proc_io after = proc_io();
        for (size_t i = 0; i < h->cfg.samples; ++i)
            fprintf(raw, "%s,%zu,%" PRIu64 "\n", phase == 0 ? "overwrite" : "get", i, latencies[i]);
        require(fflush(raw) == 0, "flush raw samples");
        emit_phase(h, phase == 0 ? "overwrite" : "get", latencies, cpu, before, after);
    }
    require(fclose(raw) == 0, "close raw latencies");
    verify_all(h, versions, body, out);
    save_state(&h->cfg, dir, versions);
    close_harness(h); free(body); free(out);
}
static void reopen_verify(struct harness *h, const char *dir)
{
    uint64_t versions[MAX_KEYS] = {0}; read_state(&h->cfg, dir, versions);
    size_t bytes = h->cfg.size == 0 ? 1 : h->cfg.size;
    uint8_t *body = malloc(bytes), *out = malloc(bytes);
    require(body != NULL && out != NULL, "verification buffers");
    uint64_t start = ticks(CLOCK_MONOTONIC), cstart = ticks(CLOCK_PROCESS_CPUTIME_ID);
    open_harness(h, dir, false);
    uint64_t cpu = ticks(CLOCK_PROCESS_CPUTIME_ID) - cstart;
    uint64_t elapsed = ticks(CLOCK_MONOTONIC) - start;
    struct counters s = counters(h);
    start = ticks(CLOCK_MONOTONIC);
    verify_all(h, versions, body, out);
    uint64_t verify_ns = ticks(CLOCK_MONOTONIC) - start;
    printf("{\"type\":\"reopen\",\"backend\":\"%s\",\"size\":%zu,\"keys\":%zu,"
           "\"key_style\":\"%s\",\"seed\":%" PRIu64 ",\"open_ns\":%" PRIu64 ","
           "\"open_cpu_ns\":%" PRIu64 ",\"open_read_calls\":%" PRIu64 ","
           "\"open_read_bytes\":%" PRIu64 ",\"verify_all_ns\":%" PRIu64 ","
           "\"verified_keys\":%zu}\n",
           h->cfg.leaf ? "leaf" : "files", h->cfg.size, h->cfg.keys,
           h->cfg.random_keys ? "random" : "prefix", h->cfg.seed, elapsed, cpu,
           s.reads, s.read_bytes, verify_ns, h->cfg.keys);
    close_harness(h); free(body); free(out);
}
int main(int argc, char **argv)
{
    struct harness h = {0};
    if (argc == 3 && strcmp(argv[1], "verify") == 0) {
        reopen_verify(&h, argv[2]); return EXIT_SUCCESS;
    }
    if (argc != 11 || strcmp(argv[1], "run") != 0) {
        fprintf(stderr, "usage: %s run leaf|files DIR SIZE KEYS WARMUP SAMPLES SEED IMAGE_BYTES prefix|random\n"
                        "       %s verify DIR\n", argv[0], argv[0]);
        return EXIT_FAILURE;
    }
    require(strcmp(argv[2], "leaf") == 0 || strcmp(argv[2], "files") == 0, "backend name");
    h.cfg.leaf = strcmp(argv[2], "leaf") == 0;
    h.cfg.size = (size_t)number(argv[4]); h.cfg.keys = (size_t)number(argv[5]);
    h.cfg.warmup = (size_t)number(argv[6]); h.cfg.samples = (size_t)number(argv[7]);
    h.cfg.seed = number(argv[8]); h.cfg.image_bytes = number(argv[9]);
    require(strcmp(argv[10], "prefix") == 0 || strcmp(argv[10], "random") == 0, "key style");
    h.cfg.random_keys = strcmp(argv[10], "random") == 0;
    require(h.cfg.size <= LS_VALUE_MAX && h.cfg.keys > 0 && h.cfg.keys <= MAX_KEYS &&
            h.cfg.samples > 0 && h.cfg.samples <= MAX_SAMPLES && h.cfg.warmup <= MAX_SAMPLES &&
            h.cfg.seed != 0 && h.cfg.image_bytes >= UINT64_C(16777216), "experiment bounds");
    run(&h, argv[3]); return EXIT_SUCCESS;
}
