/* SPDX-License-Identifier: Apache-2.0 */
#include "sim.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BLOCKS 32
#define TEST_MEMBER_BYTES ((size_t)(4194304 + TEST_BLOCKS * 4096))
#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: requirement failed: %s\n", \
                __func__, __LINE__, #condition); \
        return false; \
    } \
} while (0)

struct result {
    unsigned calls;
    enum ls_status status;
    uint64_t bytes;
};

struct aligned_buffer {
    void *allocation;
    unsigned char *bytes;
    size_t length;
};

struct fixture {
    struct sim_device sim;
    struct ls_geometry geometry;
    struct ls_backend backend;
    struct ls_volume volume;
};

static void completed(void *context, enum ls_status status, uint64_t bytes)
{
    struct result *result = context;
    result->calls++;
    result->status = status;
    result->bytes = bytes;
}

static bool buffer_create(struct aligned_buffer *buffer, size_t length)
{
    uintptr_t address;
    buffer->allocation = malloc(length + 4095);
    if (buffer->allocation == NULL)
        return false;
    address = ((uintptr_t)buffer->allocation + 4095) & ~(uintptr_t)4095;
    buffer->bytes = (unsigned char *)address;
    buffer->length = length;
    memset(buffer->bytes, 0, length);
    return true;
}

static void buffer_destroy(struct aligned_buffer *buffer)
{
    free(buffer->allocation);
    memset(buffer, 0, sizeof(*buffer));
}

static void pattern(unsigned char *bytes, size_t length, unsigned salt)
{
    size_t i;
    for (i = 0; i < length; i++)
        bytes[i] = (unsigned char)((i * 17 + salt) % 251);
}

static bool all_bytes(const unsigned char *bytes, size_t length,
                      unsigned char expected)
{
    size_t i;
    for (i = 0; i < length; i++) {
        if (bytes[i] != expected)
            return false;
    }
    return true;
}

static bool fixture_create(struct fixture *fixture)
{
    size_t i;
    memset(fixture, 0, sizeof(*fixture));
    if (!sim_init(&fixture->sim, TEST_MEMBER_BYTES))
        return false;
    memset(fixture->sim.volatile_bytes, 0xa5, 4194304);
    memset(fixture->sim.durable_bytes, 0xa5, 4194304);
    fixture->geometry.member_bytes = TEST_MEMBER_BYTES;
    fixture->geometry.logical_sector_bytes = 512;
    fixture->geometry.physical_sector_bytes = 4096;
    fixture->geometry.buffer_alignment = 4096;
    fixture->geometry.max_transfer_bytes = 8192;
    fixture->geometry.supports_flush = true;
    fixture->geometry.exclusively_owned = true;
    for (i = 0; i < LS_IDENTITY_BYTES; i++)
        fixture->geometry.identity[i] = (uint8_t)(0x40 + i);
    fixture->backend = sim_backend(&fixture->sim);
    return true;
}

static enum ls_status fixture_open(struct fixture *fixture)
{
    return ls_volume_open(&fixture->volume, &fixture->geometry,
                          fixture->geometry.identity, &fixture->backend);
}

static void fixture_destroy(struct fixture *fixture)
{
    sim_destroy(&fixture->sim);
}

static bool rejected_without_io(struct fixture *fixture, struct result *result)
{
    return fixture->sim.submissions == 0 && !fixture->sim.pending &&
           result->calls == 0;
}

static bool test_member_offsets_and_reserve(void)
{
    struct fixture f;
    struct aligned_buffer source, destination;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(f.volume.capacity_blocks == 32);
    REQUIRE(buffer_create(&source, 4096));
    REQUIRE(buffer_create(&destination, 4096));
    pattern(source.bytes, 4096, 3);

    REQUIRE(ls_volume_write(&f.volume, 0, 1, source.bytes, 4096,
                            completed, &result) == LS_OK);
    REQUIRE(result.calls == 0);
    REQUIRE(f.sim.trace[0].offset == 4194304);
    REQUIRE(f.sim.trace[0].length == 4096);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK && result.bytes == 4096);
    REQUIRE(memcmp(f.sim.volatile_bytes + 4194304, source.bytes, 4096) == 0);

    result = (struct result){0};
    REQUIRE(ls_volume_write(&f.volume, 31, 1, source.bytes, 4096,
                            completed, &result) == LS_OK);
    REQUIRE(f.sim.trace[1].offset == 4321280);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(memcmp(f.sim.volatile_bytes + 4321280, source.bytes, 4096) == 0);

    result = (struct result){0};
    REQUIRE(ls_volume_flush(&f.volume, completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK && result.bytes == 0);
    REQUIRE(all_bytes(f.sim.volatile_bytes, 4194304, 0xa5));
    REQUIRE(all_bytes(f.sim.durable_bytes, 4194304, 0xa5));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    sim_crash(&f.sim);
    memset(&f.volume, 0, sizeof(f.volume));
    REQUIRE(fixture_open(&f) == LS_OK);

    result = (struct result){0};
    REQUIRE(ls_volume_read(&f.volume, 31, 1, destination.bytes, 4096,
                           completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK && result.bytes == 4096);
    REQUIRE(memcmp(source.bytes, destination.bytes, 4096) == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&source);
    buffer_destroy(&destination);
    fixture_destroy(&f);
    return true;
}

static bool test_invalid_requests_issue_no_io(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    enum ls_status status;
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 8192));
    REQUIRE(ls_volume_read(&f.volume, 0, 0, buffer.bytes, 8192,
                           completed, &result) == LS_ERR_ARGUMENT);
    REQUIRE(ls_volume_write(&f.volume, 32, 1, buffer.bytes, 8192,
                            completed, &result) == LS_ERR_RANGE);
    REQUIRE(ls_volume_read(&f.volume, 31, 2, buffer.bytes, 8192,
                           completed, &result) == LS_ERR_RANGE);
    status = ls_volume_read(&f.volume, UINT64_MAX, 1, buffer.bytes, 8192,
                            completed, &result);
    REQUIRE(status == LS_ERR_RANGE || status == LS_ERR_OVERFLOW);
    status = ls_volume_write(&f.volume, 0, UINT64_MAX, buffer.bytes, SIZE_MAX,
                             completed, &result);
    REQUIRE(status == LS_ERR_RANGE || status == LS_ERR_OVERFLOW);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes + 1, 4096,
                           completed, &result) == LS_ERR_ARGUMENT);
    REQUIRE(ls_volume_write(&f.volume, 0, 2, buffer.bytes, 4096,
                            completed, &result) == LS_ERR_ARGUMENT);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, NULL, 4096,
                           completed, &result) == LS_ERR_ARGUMENT);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes, 4096,
                           NULL, &result) == LS_ERR_ARGUMENT);
    REQUIRE(rejected_without_io(&f, &result));
    REQUIRE(all_bytes(f.sim.volatile_bytes, 4194304, 0xa5));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_open_validation(void)
{
    struct fixture f;
    struct ls_geometry original;
    uint8_t wrong_identity[LS_IDENTITY_BYTES];
    REQUIRE(fixture_create(&f));
    original = f.geometry;
    memcpy(wrong_identity, f.geometry.identity, sizeof(wrong_identity));
    wrong_identity[0] ^= 1;
    REQUIRE(ls_volume_open(&f.volume, &f.geometry, wrong_identity,
                           &f.backend) == LS_ERR_IDENTITY);
    f.geometry.exclusively_owned = false;
    REQUIRE(fixture_open(&f) == LS_ERR_BUSY);
    f.geometry = original;
    f.geometry.supports_flush = false;
    REQUIRE(fixture_open(&f) == LS_ERR_UNSUPPORTED);
    f.geometry = original;
    f.geometry.physical_sector_bytes = 8192;
    REQUIRE(fixture_open(&f) == LS_ERR_UNSUPPORTED);
    f.geometry = original;
    f.geometry.logical_sector_bytes = 768;
    REQUIRE(fixture_open(&f) == LS_ERR_UNSUPPORTED);
    f.geometry = original;
    f.geometry.buffer_alignment = 3;
    REQUIRE(fixture_open(&f) == LS_ERR_UNSUPPORTED);
    f.geometry = original;
    f.geometry.max_transfer_bytes = 4095;
    REQUIRE(fixture_open(&f) == LS_ERR_UNSUPPORTED);
    REQUIRE(f.sim.submissions == 0);
    REQUIRE(all_bytes(f.sim.volatile_bytes, 4194304, 0xa5));
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4194304, TEST_BLOCKS * 4096, 0));
    f.geometry = original;
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(fixture_open(&f) == LS_ERR_BUSY);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    fixture_destroy(&f);
    return true;
}

static bool test_capacity_rounds_down_to_pages(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    f.geometry.member_bytes = 4194304 + 31 * 4096 + 511;
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(f.volume.capacity_blocks == 28);
    REQUIRE(buffer_create(&buffer, 4096));
    REQUIRE(ls_volume_write(&f.volume, 28, 1, buffer.bytes, 4096,
                            completed, &result) == LS_ERR_RANGE);
    REQUIRE(rejected_without_io(&f, &result));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_split_transfer_order_and_busy(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0}, rejected = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 20480));
    pattern(buffer.bytes, 20480, 31);
    REQUIRE(ls_volume_write(&f.volume, 2, 5, buffer.bytes, 20480,
                            completed, &result) == LS_OK);
    REQUIRE(f.sim.submissions == 1 && result.calls == 0);
    REQUIRE(ls_volume_flush(&f.volume, completed, &rejected) == LS_ERR_BUSY);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes, 4096,
                           completed, &rejected) == LS_ERR_BUSY);
    REQUIRE(ls_volume_close(&f.volume) == LS_ERR_BUSY);
    REQUIRE(f.sim.trace[0].offset == 4202496 && f.sim.trace[0].length == 8192);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(f.sim.submissions == 2 && result.calls == 0);
    REQUIRE(f.sim.trace[1].offset == 4210688 && f.sim.trace[1].length == 8192);
    REQUIRE(f.sim.trace[1].buffer == buffer.bytes + 8192);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(f.sim.submissions == 3 && result.calls == 0);
    REQUIRE(f.sim.trace[2].offset == 4218880 && f.sim.trace[2].length == 4096);
    REQUIRE(f.sim.trace[2].buffer == buffer.bytes + 16384);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK && result.bytes == 20480);
    REQUIRE(rejected.calls == 0);
    REQUIRE(!sim_pump(&f.sim));
    REQUIRE(memcmp(f.sim.volatile_bytes + 4202496, buffer.bytes, 20480) == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_short_write_fences_partial_request(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0}, rejected = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 20480));
    pattern(buffer.bytes, 20480, 47);
    sim_fault_at(&f.sim, 2, SIM_FAULT_SHORT, 512);
    REQUIRE(ls_volume_write(&f.volume, 0, 5, buffer.bytes, 20480,
                            completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_ERR_IO && result.bytes == 8192);
    REQUIRE(f.sim.submissions == 2 && !f.sim.pending);
    REQUIRE(memcmp(f.sim.volatile_bytes + 4194304, buffer.bytes, 8704) == 0);
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4203008, 20480 - 8704, 0));
    REQUIRE(ls_volume_write(&f.volume, 0, 1, buffer.bytes, 4096,
                            completed, &rejected) == LS_ERR_FENCED);
    REQUIRE(ls_volume_flush(&f.volume, completed, &rejected) == LS_ERR_FENCED);
    REQUIRE(rejected.calls == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_short_read_is_error(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 4096));
    memset(buffer.bytes, 0x7c, 4096);
    memset(f.sim.volatile_bytes + 4194304, 0x36, 4096);
    sim_fault_at(&f.sim, 1, SIM_FAULT_SHORT, 513);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes, 4096,
                           completed, &result) == LS_OK);
    REQUIRE(all_bytes(buffer.bytes, 4096, 0x7c));
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_ERR_IO && result.bytes == 0);
    REQUIRE(all_bytes(buffer.bytes, 513, 0x36));
    REQUIRE(all_bytes(buffer.bytes + 513, 4096 - 513, 0x7c));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_submit_rejection_has_no_callback(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 4096));
    memset(buffer.bytes, 0x72, 4096);
    sim_fault_at(&f.sim, 1, SIM_FAULT_REJECT, 0);
    REQUIRE(ls_volume_write(&f.volume, 0, 1, buffer.bytes, 4096,
                            completed, &result) == LS_ERR_IO);
    REQUIRE(result.calls == 0 && f.sim.callbacks == 0);
    REQUIRE(!sim_pump(&f.sim));
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4194304, 4096, 0));
    REQUIRE(ls_volume_flush(&f.volume, completed, &result) == LS_ERR_FENCED);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_later_submit_rejection_completes_once(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 20480));
    memset(buffer.bytes, 0x62, 20480);
    sim_fault_at(&f.sim, 2, SIM_FAULT_REJECT, 0);
    REQUIRE(ls_volume_write(&f.volume, 0, 5, buffer.bytes, 20480,
                            completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_ERR_IO && result.bytes == 8192);
    REQUIRE(f.sim.submissions == 2 && f.sim.callbacks == 1);
    REQUIRE(!sim_pump(&f.sim));
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4194304, 8192, 0x62));
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4202496, 12288, 0));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_successful_flush_survives_crash(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    unsigned char expected[8192];
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 8192));
    pattern(expected, sizeof(expected), 113);
    memcpy(buffer.bytes, expected, sizeof(expected));
    REQUIRE(ls_volume_write(&f.volume, 4, 2, buffer.bytes, 8192,
                            completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(all_bytes(f.sim.durable_bytes + 4210688, 8192, 0));
    result = (struct result){0};
    REQUIRE(ls_volume_flush(&f.volume, completed, &result) == LS_OK);
    REQUIRE(result.calls == 0);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    sim_crash(&f.sim);
    memset(&f.volume, 0, sizeof(f.volume));
    REQUIRE(fixture_open(&f) == LS_OK);
    memset(buffer.bytes, 0, 8192);
    result = (struct result){0};
    REQUIRE(ls_volume_read(&f.volume, 4, 2, buffer.bytes, 8192,
                           completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK && result.bytes == 8192);
    REQUIRE(memcmp(buffer.bytes, expected, sizeof(expected)) == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_completed_write_without_flush_can_be_lost(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 4096));
    memset(buffer.bytes, 0xf3, 4096);
    REQUIRE(ls_volume_write(&f.volume, 0, 1, buffer.bytes, 4096,
                            completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4194304, 4096, 0xf3));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    sim_crash(&f.sim);
    memset(&f.volume, 0, sizeof(f.volume));
    REQUIRE(fixture_open(&f) == LS_OK);
    result = (struct result){0};
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes, 4096,
                           completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(all_bytes(buffer.bytes, 4096, 0));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_failed_flush_can_persist_partial_prefix(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0}, rejected = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 8192));
    memset(buffer.bytes, 0x9b, 8192);
    REQUIRE(ls_volume_write(&f.volume, 0, 2, buffer.bytes, 8192,
                            completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    sim_fault_at(&f.sim, 2, SIM_FAULT_FLUSH_PREFIX, 4194304 + 4096 + 17);
    result = (struct result){0};
    REQUIRE(ls_volume_flush(&f.volume, completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_ERR_DURABILITY);
    REQUIRE(ls_volume_write(&f.volume, 2, 1, buffer.bytes, 4096,
                            completed, &rejected) == LS_ERR_FENCED);
    REQUIRE(rejected.calls == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    sim_crash(&f.sim);
    memset(&f.volume, 0, sizeof(f.volume));
    REQUIRE(fixture_open(&f) == LS_OK);
    memset(buffer.bytes, 0xcc, 8192);
    result = (struct result){0};
    REQUIRE(ls_volume_read(&f.volume, 0, 2, buffer.bytes, 8192,
                           completed, &result) == LS_OK);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_OK);
    REQUIRE(all_bytes(buffer.bytes, 4113, 0x9b));
    REQUIRE(all_bytes(buffer.bytes + 4113, 8192 - 4113, 0));
    REQUIRE(all_bytes(f.sim.durable_bytes, 4194304, 0xa5));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

static bool test_lost_ownership_drains_without_success(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0}, rejected = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 12288));
    REQUIRE(ls_volume_write(&f.volume, 0, 3, buffer.bytes, 12288,
                            completed, &result) == LS_OK);
    ls_volume_fence(&f.volume, LS_ERR_IDENTITY);
    REQUIRE(ls_volume_flush(&f.volume, completed, &rejected) == LS_ERR_FENCED);
    REQUIRE(ls_volume_close(&f.volume) == LS_ERR_BUSY);
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(result.calls == 1 && result.status == LS_ERR_FENCED);
    REQUIRE(f.sim.submissions == 1 && !f.sim.pending);
    REQUIRE(rejected.calls == 0);
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

struct release_context {
    struct result result;
    struct aligned_buffer *buffer;
};

static void completed_and_release(void *context, enum ls_status status,
                                   uint64_t bytes)
{
    struct release_context *release = context;
    completed(&release->result, status, bytes);
    buffer_destroy(release->buffer);
}

static bool test_buffer_owned_until_deferred_completion(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct release_context release;
    unsigned char expected[4096];
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 4096));
    pattern(expected, sizeof(expected), 149);
    memcpy(buffer.bytes, expected, sizeof(expected));
    release = (struct release_context){{0}, &buffer};
    REQUIRE(ls_volume_write(&f.volume, 0, 1, buffer.bytes, 4096,
                            completed_and_release, &release) == LS_OK);
    REQUIRE(release.result.calls == 0 && buffer.allocation != NULL);
    REQUIRE(f.sim.request.buffer == buffer.bytes);
    REQUIRE(all_bytes(f.sim.volatile_bytes + 4194304, 4096, 0));
    REQUIRE(sim_pump(&f.sim));
    REQUIRE(release.result.calls == 1 && release.result.status == LS_OK);
    REQUIRE(buffer.allocation == NULL && !f.sim.pending);
    REQUIRE(memcmp(f.sim.volatile_bytes + 4194304, expected, sizeof(expected)) == 0);
    REQUIRE(!sim_pump(&f.sim));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    fixture_destroy(&f);
    return true;
}

static bool test_closed_volume_rejects_io(void)
{
    struct fixture f;
    struct aligned_buffer buffer;
    struct result result = {0};
    REQUIRE(fixture_create(&f));
    REQUIRE(fixture_open(&f) == LS_OK);
    REQUIRE(buffer_create(&buffer, 4096));
    REQUIRE(ls_volume_close(&f.volume) == LS_OK);
    REQUIRE(ls_volume_read(&f.volume, 0, 1, buffer.bytes, 4096,
                           completed, &result) == LS_ERR_CLOSED);
    REQUIRE(ls_volume_write(&f.volume, 0, 1, buffer.bytes, 4096,
                            completed, &result) == LS_ERR_CLOSED);
    REQUIRE(ls_volume_flush(&f.volume, completed, &result) == LS_ERR_CLOSED);
    REQUIRE(rejected_without_io(&f, &result));
    buffer_destroy(&buffer);
    fixture_destroy(&f);
    return true;
}

int main(void)
{
    static const struct {
        const char *name;
        bool (*run)(void);
    } tests[] = {
        {"member offsets and reserve sentinel", test_member_offsets_and_reserve},
        {"invalid requests issue no I/O", test_invalid_requests_issue_no_io},
        {"identity, ownership and geometry validation", test_open_validation},
        {"capacity rounds down to complete metadata pages", test_capacity_rounds_down_to_pages},
        {"split transfer ordering and one outstanding operation", test_split_transfer_order_and_busy},
        {"short write fences a partially completed request", test_short_write_fences_partial_request},
        {"short read is an I/O error", test_short_read_is_error},
        {"initial submit rejection has no callback", test_submit_rejection_has_no_callback},
        {"later submit rejection completes once", test_later_submit_rejection_completes_once},
        {"successful flush survives simulated crash", test_successful_flush_survives_crash},
        {"completed unflushed write can be lost", test_completed_write_without_flush_can_be_lost},
        {"failed flush can leave a durable partial prefix", test_failed_flush_can_persist_partial_prefix},
        {"ownership loss drains without reporting success", test_lost_ownership_drains_without_success},
        {"buffer lives through deferred completion", test_buffer_owned_until_deferred_completion},
        {"closed volume rejects I/O", test_closed_volume_rejects_io}
    };
    size_t i;
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!tests[i].run()) {
            fprintf(stderr, "FAIL: %s\n", tests[i].name);
            return EXIT_FAILURE;
        }
        printf("PASS: %s\n", tests[i].name);
    }
    printf("%zu deterministic block contract tests passed (simulator only).\n",
           sizeof(tests) / sizeof(tests[0]));
    return EXIT_SUCCESS;
}
