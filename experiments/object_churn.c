/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "bench_image.h"
#include "leafstor/object.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define MEMBER_BYTES UINT64_C(16777216)
#define FILL_LIMIT UINT64_C(1024)
#define RESUME_WRITES UINT64_C(32)
#define VALUE_BYTES 4096u

/* This file is only a fixture oracle. OPEN must recover the object exclusively
 * from the image; the oracle supplies identity and expected result, no index. */
struct fixture {
    struct bench_identity identity;
    uint8_t uuid[LS_UUID_BYTES];
    uint64_t version, generation, fill_successes, resumed;
};

struct completion {
    unsigned calls;
    enum ls_object_status status;
    size_t bytes;
};

static const uint8_t object_key[] = "churn/object";

static void fail(const char *message)
{
    fprintf(stderr, "object-churn: %s\n", message);
    exit(EXIT_FAILURE);
}

static void fail_errno(const char *message)
{
    fprintf(stderr, "object-churn: %s: %s\n", message, strerror(errno));
    exit(EXIT_FAILURE);
}

static void make_path(char path[PATH_MAX], const char *directory, const char *name)
{
    int n = snprintf(path, PATH_MAX, "%s/%s", directory, name);
    if (n < 0 || n >= PATH_MAX)
        fail("fixture path is too long");
}

static int sync_fd(int fd)
{
    int result;
    do {
        result = fsync(fd);
    } while (result < 0 && errno == EINTR);
    return result;
}

static void encode_hex(char result[33], const uint8_t bytes[16])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; ++i) {
        result[i * 2] = digits[bytes[i] >> 4];
        result[i * 2 + 1] = digits[bytes[i] & 15u];
    }
    result[32] = '\0';
}

static unsigned hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (unsigned)(c - 'a') + 10u;
    fail("malformed fixture identity");
    return 0;
}

static void decode_hex(uint8_t result[16], const char *text)
{
    if (strlen(text) != 32)
        fail("malformed fixture identity length");
    for (size_t i = 0; i < 16; ++i)
        result[i] = (uint8_t)(hex_digit(text[i * 2]) * 16u + hex_digit(text[i * 2 + 1]));
}

static void random_uuid(uint8_t uuid[LS_UUID_BYTES])
{
    size_t done = 0;
    while (done < LS_UUID_BYTES) {
        ssize_t n = getrandom(uuid + done, LS_UUID_BYTES - done, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            fail_errno("generate fixture UUID");
        done += (size_t)n;
    }
    uint8_t any = 0;
    for (size_t i = 0; i < LS_UUID_BYTES; ++i)
        any |= uuid[i];
    if (any == 0)
        fail("random fixture UUID was zero");
}

static void write_fixture(int dir_fd, const struct fixture *fixture, bool update)
{
    const char *name = update ? "churn-state.next" : "churn-state.txt";
    char member[33], uuid[33];
    encode_hex(member, fixture->identity.member);
    encode_hex(uuid, fixture->uuid);
    int fd = openat(dir_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        fail_errno("create fixture oracle");
    FILE *file = fdopen(fd, "w");
    if (file == NULL)
        fail_errno("open fixture oracle stream");
    if (fprintf(file, "LEAFSTOR_CHURN_1\n%" PRIu64 " %" PRIu64 " %" PRIu64
                " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n%s\n%s\n",
                fixture->identity.device, fixture->identity.inode, fixture->identity.bytes,
                fixture->version, fixture->generation, fixture->fill_successes,
                fixture->resumed, member, uuid) < 0 || fflush(file) != 0 || sync_fd(fd) < 0)
        fail_errno("persist fixture oracle");
    if (fclose(file) != 0)
        fail_errno("close fixture oracle");
    if (update && renameat(dir_fd, name, dir_fd, "churn-state.txt") < 0)
        fail_errno("publish updated fixture oracle");
    if (sync_fd(dir_fd) < 0)
        fail_errno("persist fixture directory");
}

static struct fixture read_fixture(int dir_fd)
{
    struct fixture fixture = {0};
    struct stat st;
    char magic[32], member[33], uuid[33], trailing[2];
    int fd = openat(dir_fd, "churn-state.txt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        fail_errno("open fixture oracle");
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1)
        fail("fixture oracle is not a singly linked regular file");
    FILE *file = fdopen(fd, "r");
    if (file == NULL)
        fail_errno("read fixture oracle stream");
    int count = fscanf(file, "%31s %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
                       " %" SCNu64 " %" SCNu64 " %" SCNu64 " %32s %32s",
                       magic, &fixture.identity.device, &fixture.identity.inode,
                       &fixture.identity.bytes, &fixture.version, &fixture.generation,
                       &fixture.fill_successes, &fixture.resumed, member, uuid);
    if (count != 10 || strcmp(magic, "LEAFSTOR_CHURN_1") != 0 ||
        fscanf(file, "%1s", trailing) != EOF || ferror(file))
        fail("malformed fixture oracle");
    if (fclose(file) != 0)
        fail_errno("close fixture oracle");
    decode_hex(fixture.identity.member, member);
    decode_hex(fixture.uuid, uuid);
    if (fixture.identity.bytes != MEMBER_BYTES || fixture.fill_successes < 2 ||
        fixture.fill_successes >= FILL_LIMIT ||
        (fixture.resumed != 0 && fixture.resumed != RESUME_WRITES) ||
        fixture.version != fixture.fill_successes + fixture.resumed ||
        fixture.generation != fixture.version + 2)
        fail("inconsistent fixture oracle");
    return fixture;
}

static void object_done(void *context, enum ls_object_status status, size_t bytes)
{
    struct completion *completion = context;
    ++completion->calls;
    completion->status = status;
    completion->bytes = bytes;
}

static enum ls_object_status run_request(struct bench_image *image, struct ls_store *store,
                                         const struct ls_object_request *request,
                                         size_t *bytes)
{
    struct completion completion = {0};
    enum ls_object_status status = ls_object_submit(store, request, object_done, &completion);
    if (status != LS_OBJ_OK) {
        if (completion.calls != 0 || image->pending)
            fail("rejected submission produced work or a callback");
        *bytes = 0;
        return status;
    }
    while (completion.calls == 0) {
        if (!bench_image_poll(image))
            fail("accepted operation stopped without completion");
    }
    if (completion.calls != 1 || image->pending)
        fail("operation did not complete exactly once");
    *bytes = completion.bytes;
    return completion.status;
}

static void require_operation(struct bench_image *image, struct ls_store *store,
                              enum ls_object_op operation)
{
    struct ls_object_request request = {.op = operation, .bucket = "lab"};
    size_t bytes = 0;
    enum ls_object_status status = run_request(image, store, &request, &bytes);
    if (status != LS_OBJ_OK || bytes != 0) {
        fprintf(stderr, "object-churn: setup/open failed: %s\n", ls_object_status_string(status));
        exit(EXIT_FAILURE);
    }
}

static void make_payload(uint8_t payload[VALUE_BYTES], uint64_t version)
{
    for (size_t i = 0; i < VALUE_BYTES; ++i)
        payload[i] = (uint8_t)((i % 251u) ^ (uint8_t)(version >> ((i % 8u) * 8u)));
}

static enum ls_object_status put_version(struct bench_image *image, struct ls_store *store,
                                         uint64_t version)
{
    uint8_t payload[VALUE_BYTES];
    make_payload(payload, version);
    struct ls_object_request request = {
        .op = LS_OBJ_PUT, .bucket = "lab", .key = object_key,
        .key_len = sizeof(object_key) - 1, .body = payload,
        .body_len = sizeof(payload), .size = sizeof(payload)
    };
    size_t bytes = 0;
    enum ls_object_status status = run_request(image, store, &request, &bytes);
    if ((status == LS_OBJ_OK && bytes != sizeof(payload)) ||
        (status != LS_OBJ_OK && bytes != 0))
        fail("PUT completion length differs from its result");
    return status;
}

static void verify_version(struct bench_image *image, struct ls_store *store,
                           const struct fixture *fixture)
{
    uint8_t expected[VALUE_BYTES], actual[VALUE_BYTES];
    make_payload(expected, fixture->version);
    memset(actual, 0xcc, sizeof(actual));
    struct ls_object_request request = {
        .op = LS_OBJ_GET, .bucket = "lab", .key = object_key,
        .key_len = sizeof(object_key) - 1, .out = actual, .out_capacity = sizeof(actual)
    };
    size_t bytes = 0;
    if (run_request(image, store, &request, &bytes) != LS_OBJ_OK ||
        bytes != sizeof(actual) || memcmp(actual, expected, sizeof(actual)) != 0 ||
        ls_store_generation(store) != fixture->generation)
        fail("last acknowledged value or generation did not survive");
}

static void print_stats(const struct bench_io_stats *stats)
{
    printf("{\"read_calls\":%" PRIu64 ",\"write_calls\":%" PRIu64
           ",\"read_bytes\":%" PRIu64 ",\"write_bytes\":%" PRIu64
           ",\"flushes\":%" PRIu64 "}", stats->read_calls, stats->write_calls,
           stats->read_bytes, stats->write_bytes, stats->flushes);
}

static struct bench_io_stats subtract_stats(struct bench_io_stats after,
                                            struct bench_io_stats before)
{
    return (struct bench_io_stats){
        after.read_calls - before.read_calls, after.write_calls - before.write_calls,
        after.read_bytes - before.read_bytes, after.write_bytes - before.write_bytes,
        after.flushes - before.flushes
    };
}

static void fill(int dir_fd, struct bench_image *image, struct ls_volume *volume,
                 struct ls_store *store, struct fixture *fixture)
{
    require_operation(image, store, LS_OBJ_INIT);
    require_operation(image, store, LS_OBJ_CREATE);
    bench_image_reset_stats(image);
    struct bench_io_stats rejected = {0};
    enum ls_object_status failure = LS_OBJ_OK;
    for (uint64_t version = 1; version <= FILL_LIMIT; ++version) {
        struct bench_io_stats before = image->stats;
        failure = put_version(image, store, version);
        if (failure != LS_OBJ_OK) {
            rejected = subtract_stats(image->stats, before);
            break;
        }
        fixture->version = version;
        fixture->fill_successes++;
        fixture->generation = ls_store_generation(store);
    }
    struct bench_io_stats fill_stats = image->stats;
    if (failure != LS_OBJ_NO_SPACE || fixture->fill_successes < 2 ||
        rejected.write_calls != 0 || rejected.write_bytes != 0 || rejected.flushes != 0)
        fail("expected bounded NO_SPACE with zero rejected writes and flushes");
    verify_version(image, store, fixture);
    if (bench_image_verify_reserve(image) < 0)
        fail_errno("verify member reserve after exhaustion");
    write_fixture(dir_fd, fixture, false);
    /* Derived from this fixture's actual successful operations: 4 anchor blocks,
     * INIT's 4-block catalog, CREATE's two 4-block pages, then 9 new blocks per
     * PUT. M1 retains all successful allocations until reopen. Slot overwrites
     * consume no additional allocation. This is not filesystem/device usage. */
    uint64_t retained = 16 + 9 * fixture->fill_successes;
    printf("{\"phase\":\"fill\",\"member_bytes\":%" PRIu64
           ",\"capacity_blocks\":%" PRIu64 ",\"success_count\":%" PRIu64
           ",\"overwrite_count\":%" PRIu64 ",\"last_version\":%" PRIu64
           ",\"generation\":%" PRIu64 ",\"failure\":\"no_space\""
           ",\"live_payload_bytes\":%u,\"retained_blocks_derived\":%" PRIu64
           ",\"protected_blocks_after_reopen_derived\":22,\"fill_io\":",
           fixture->identity.bytes, volume->capacity_blocks, fixture->fill_successes,
           fixture->fill_successes - 1, fixture->version, fixture->generation,
           VALUE_BYTES, retained);
    print_stats(&fill_stats);
    printf(",\"rejected_io\":");
    print_stats(&rejected);
    printf(",\"value_verified\":true,\"reserve_verified\":true}\n");
}

static void resume(int dir_fd, struct bench_image *image, struct ls_store *store,
                   struct fixture *fixture, bool verify_only)
{
    bench_image_reset_stats(image);
    require_operation(image, store, LS_OBJ_OPEN);
    if (ls_store_read_only(store))
        fail("reopened volume unexpectedly became read-only");
    verify_version(image, store, fixture);
    struct bench_io_stats reopen_stats = image->stats;
    if (reopen_stats.write_calls != 0 || reopen_stats.flushes != 0)
        fail("OPEN/GET unexpectedly wrote or flushed");
    if (!verify_only) {
        if (fixture->resumed != 0)
            fail("fixture already completed its resume phase");
        bench_image_reset_stats(image);
        for (uint64_t i = 0; i < RESUME_WRITES; ++i) {
            if (put_version(image, store, fixture->version + 1) != LS_OBJ_OK)
                fail("reopen did not restore space for all 32 writes");
            fixture->version++;
            fixture->resumed++;
            fixture->generation = ls_store_generation(store);
        }
    }
    struct bench_io_stats resume_stats = image->stats;
    verify_version(image, store, fixture);
    if (bench_image_verify_reserve(image) < 0)
        fail_errno("verify member reserve after reopen");
    if (!verify_only)
        write_fixture(dir_fd, fixture, true);
    printf("{\"phase\":\"%s\",\"success_count\":%" PRIu64
           ",\"last_version\":%" PRIu64 ",\"generation\":%" PRIu64
           ",\"live_payload_bytes\":%u,\"protected_blocks_on_reopen_derived\":22"
           ",\"retained_blocks_after_writes_derived\":%" PRIu64 ",\"reopen_io\":",
           verify_only ? "verify" : "resume", verify_only ? UINT64_C(0) : RESUME_WRITES,
           fixture->version, fixture->generation, VALUE_BYTES,
           verify_only ? UINT64_C(22) : 22 + 9 * RESUME_WRITES);
    print_stats(&reopen_stats);
    if (!verify_only) {
        printf(",\"resume_io\":");
        print_stats(&resume_stats);
    }
    printf(",\"value_verified\":true,\"reserve_verified\":true}\n");
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "fill") != 0 && strcmp(argv[1], "resume") != 0 &&
                      strcmp(argv[1], "verify") != 0)) {
        fprintf(stderr, "usage: %s fill|resume|verify PRIVATE_DIRECTORY\n", argv[0]);
        return EXIT_FAILURE;
    }
    bool filling = strcmp(argv[1], "fill") == 0;
    bool verify_only = strcmp(argv[1], "verify") == 0;
    int dir_fd = open(argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0)
        fail_errno("open private fixture directory");
    struct fixture fixture = {0};
    struct bench_image image = {0};
    struct ls_volume volume = {0};
    char image_path[PATH_MAX];
    make_path(image_path, argv[2], "churn.img");
    if (filling) {
        struct stat st;
        if (fstatat(dir_fd, "churn-state.txt", &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            fail("fill requires a fresh private directory without a fixture oracle");
        if (bench_image_create(&image, image_path, MEMBER_BYTES, &fixture.identity) < 0)
            fail_errno("create disposable churn image");
        random_uuid(fixture.uuid);
    } else {
        fixture = read_fixture(dir_fd);
        if (bench_image_open(&image, image_path, &fixture.identity) < 0)
            fail_errno("open matching disposable churn image");
    }
    if (bench_image_bind(&image, &volume) != LS_OK)
        fail("bind disposable churn volume");
    struct ls_store *store = ls_store_create(&volume, fixture.uuid);
    if (store == NULL)
        fail("create object handle");
    if (filling)
        fill(dir_fd, &image, &volume, store, &fixture);
    else
        resume(dir_fd, &image, store, &fixture, verify_only);
    if (ls_store_destroy(store) != LS_OBJ_OK || ls_volume_close(&volume) != LS_OK ||
        bench_image_close(&image) < 0 || close(dir_fd) < 0)
        fail("close fixture cleanly");
    if (fflush(stdout) != 0)
        fail_errno("write JSON result");
    return EXIT_SUCCESS;
}
