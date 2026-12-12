/* SPDX-License-Identifier: Apache-2.0 */
/* Disposable Linux regular-file smoke harness, not a hardware adapter. */
#define _GNU_SOURCE
#include "leafstor/block.h"
#include "object_image.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "spdk/bdev.h"
#include "spdk/bdev_module.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/thread.h"
#include "module/bdev/aio/bdev_aio.h"

#define IMAGE_BYTES UINT64_C(16777216)
#define IO_BYTES 4096U
#define BDEV_NAME "leafstor_disposable_image"

enum step { WRITE_FIRST, WRITE_LAST, FLUSH, READ_FIRST, READ_LAST, FINISHED };

struct harness {
    struct ls_volume volume;
    struct object_command *command;
    int command_result;
    struct spdk_bdev_desc *desc;
    struct spdk_bdev *bdev;
    struct spdk_io_channel *channel;
    struct spdk_thread *thread;
    int image_fd;
    struct stat identity;
    uint8_t fixture_id[LS_IDENTITY_BYTES];
    unsigned char bytes[IO_BYTES];
    enum step step;
    bool cancelled;
    bool stopping;
    uint64_t submissions;
};

struct request {
    struct harness *app;
    enum ls_operation operation;
    uint64_t offset;
    uint64_t length;
    void *caller_buffer;
    void *dma_buffer;
    ls_backend_completion completion;
    void *completion_context;
};

/* The claim protects this SPDK process; flock protects cooperating harnesses.
 * Neither constitutes production device fencing against arbitrary writers. */
static struct spdk_bdev_module claim_owner = { .name = "leafstor_image_claim" };
static struct harness app = { .image_fd = -1 };

static void stop_harness(struct harness *h, int result)
{
    if (h->stopping) {
        return;
    }
    if (ls_volume_close(&h->volume) == LS_ERR_BUSY) {
        h->cancelled = true;
        return;
    }
    h->stopping = true;
    if (h->channel != NULL) {
        spdk_put_io_channel(h->channel);
        h->channel = NULL;
    }
    if (h->desc != NULL) {
        spdk_bdev_close(h->desc);
        h->desc = NULL;
    }
    spdk_app_stop(result);
}

static bool identity_matches(struct harness *h)
{
    struct stat current;
    return fstat(h->image_fd, &current) == 0 && S_ISREG(current.st_mode) &&
           current.st_dev == h->identity.st_dev &&
           current.st_ino == h->identity.st_ino &&
           current.st_size == h->identity.st_size &&
           current.st_uid == geteuid() && current.st_nlink == 1;
}

static void release_request(struct request *r, enum ls_status status)
{
    ls_backend_completion completion = r->completion;
    void *context = r->completion_context;
    uint64_t transferred = status == LS_OK && r->operation != LS_FLUSH ? r->length : 0;
    if (status == LS_OK && r->operation == LS_READ) {
        memcpy(r->caller_buffer, r->dma_buffer, (size_t)r->length);
    }
    spdk_dma_free(r->dma_buffer);
    free(r);
    completion(context, status, transferred);
}

static void io_complete(struct spdk_bdev_io *io, bool success, void *context)
{
    struct request *r = context;
    enum ls_status status = LS_OK;
    if (!success) {
        status = r->operation == LS_FLUSH ? LS_ERR_DURABILITY : LS_ERR_IO;
    }
    spdk_bdev_free_io(io);
    release_request(r, status);
}

static void issue_request(void *context)
{
    struct request *r = context;
    struct harness *h = r->app;
    int rc;
    if (h->cancelled || !identity_matches(h)) {
        ls_volume_fence(&h->volume, LS_ERR_IDENTITY);
        release_request(r, LS_ERR_IDENTITY);
        return;
    }
    if (r->operation == LS_READ) {
        rc = spdk_bdev_read(h->desc, h->channel, r->dma_buffer, r->offset,
                            r->length, io_complete, r);
    } else if (r->operation == LS_WRITE) {
        rc = spdk_bdev_write(h->desc, h->channel, r->dma_buffer, r->offset,
                             r->length, io_complete, r);
    } else {
        rc = spdk_bdev_flush(h->desc, h->channel, r->offset, r->length,
                             io_complete, r);
    }
    /* SPDK guarantees no callback on a nonzero submit return. The LeafStor
     * request was already accepted, so complete it here, on the deferred turn.
     * This small harness reports pressure instead of adding a retry queue. */
    if (rc != 0) {
        release_request(r, rc == -ENOMEM ? LS_ERR_NOMEM :
                        (r->operation == LS_FLUSH ? LS_ERR_DURABILITY : LS_ERR_IO));
    }
}

static enum ls_status backend_submit(void *context, enum ls_operation operation,
                                    uint64_t offset, uint64_t length, void *buffer,
                                    ls_backend_completion completion, void *completion_context)
{
    struct harness *h = context;
    struct request *r;
    if (spdk_get_thread() != h->thread || !identity_matches(h)) {
        return LS_ERR_IDENTITY;
    }
    if (operation != LS_FLUSH && length > IO_BYTES) {
        return LS_ERR_ARGUMENT;
    }
    r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return LS_ERR_NOMEM;
    }
    r->app = h;
    r->operation = operation;
    r->offset = offset;
    r->length = length;
    r->caller_buffer = buffer;
    r->completion = completion;
    r->completion_context = completion_context;
    if (operation != LS_FLUSH) {
        r->dma_buffer = spdk_dma_zmalloc((size_t)length,
                                         spdk_bdev_get_buf_align(h->bdev), NULL);
        if (r->dma_buffer == NULL) {
            free(r);
            return LS_ERR_NOMEM;
        }
        if (operation == LS_WRITE) {
            memcpy(r->dma_buffer, buffer, (size_t)length);
        }
    }
    /* Deferring submission also prevents an inline SPDK completion from
     * violating LeafStor's explicitly deferred backend callback contract. */
    if (spdk_thread_send_msg(h->thread, issue_request, r) != 0) {
        spdk_dma_free(r->dma_buffer);
        free(r);
        return LS_ERR_NOMEM;
    }
    h->submissions++;
    return LS_OK;
}

static void fill_pattern(unsigned char *bytes, unsigned seed)
{
    size_t i;
    for (i = 0; i < IO_BYTES; ++i) {
        bytes[i] = (unsigned char)((i + seed) % 251);
    }
}

static bool pattern_matches(const unsigned char *bytes, unsigned seed)
{
    size_t i;
    for (i = 0; i < IO_BYTES; ++i) {
        if (bytes[i] != (unsigned char)((i + seed) % 251)) {
            return false;
        }
    }
    return true;
}

static void advance(struct harness *h);

static void completed(void *context, enum ls_status status, uint64_t transferred)
{
    struct harness *h = context;
    uint64_t expected = h->step == FLUSH ? 0 : IO_BYTES;
    if (h->cancelled || status != LS_OK || transferred != expected ||
        (h->step == READ_FIRST && !pattern_matches(h->bytes, 17)) ||
        (h->step == READ_LAST && !pattern_matches(h->bytes, 93))) {
        fprintf(stderr, "I/O step %d failed: %s, bytes=%" PRIu64 "\n",
                h->step, ls_status_string(status), transferred);
        stop_harness(h, 1);
        return;
    }
    h->step++;
    advance(h);
}

static void advance(struct harness *h)
{
    enum ls_status status;
    uint64_t last = h->volume.capacity_blocks - 1;
    switch (h->step) {
    case WRITE_FIRST:
    case WRITE_LAST:
        fill_pattern(h->bytes, h->step == WRITE_FIRST ? 17 : 93);
        status = ls_volume_write(&h->volume, h->step == WRITE_FIRST ? 0 : last,
                                 1, h->bytes, sizeof(h->bytes), completed, h);
        break;
    case FLUSH:
        status = ls_volume_flush(&h->volume, completed, h);
        break;
    case READ_FIRST:
    case READ_LAST:
        memset(h->bytes, 0, sizeof(h->bytes));
        status = ls_volume_read(&h->volume, h->step == READ_FIRST ? 0 : last,
                                1, h->bytes, sizeof(h->bytes), completed, h);
        break;
    case FINISHED:
        printf("SPDK AIO: first/last block verified; capacity=%" PRIu64
               " blocks; backend submissions=%" PRIu64 "\n",
               h->volume.capacity_blocks, h->submissions);
        stop_harness(h, 0);
        return;
    default:
        stop_harness(h, 1);
        return;
    }
    if (status != LS_OK) {
        fprintf(stderr, "Admission failed: %s\n", ls_status_string(status));
        stop_harness(h, 1);
    }
}

static void bdev_event(enum spdk_bdev_event_type event, struct spdk_bdev *bdev, void *context)
{
    struct harness *h = context;
    (void)bdev;
    fprintf(stderr, "Unexpected bdev event %d; fencing image\n", event);
    h->cancelled = true;
    ls_volume_fence(&h->volume, LS_ERR_IDENTITY);
    if (!h->volume.pending) {
        stop_harness(h, 1);
    }
}

static void shutdown_requested(void)
{
    app.cancelled = true;
    ls_volume_fence(&app.volume, LS_ERR_CLOSED);
    if (!app.volume.pending) {
        stop_harness(&app, 1);
    }
}

static void stop_object(void *context, int result)
{
    struct harness *h = context;
    h->command_result = result;
    stop_harness(h, result);
}

static void open_harness(void *context)
{
    struct harness *h = context;
    struct ls_geometry geometry = {0};
    struct ls_backend backend = { .context = h, .submit = backend_submit };
    enum ls_status status;
    int rc;
    if (h->cancelled) {
        stop_harness(h, 1);
        return;
    }
    /* The single-writer claim promotes this descriptor to writable. */
    rc = spdk_bdev_open_ext(BDEV_NAME, false, bdev_event, h, &h->desc);
    if (rc == 0) {
        rc = spdk_bdev_module_claim_bdev_desc(h->desc,
                    SPDK_BDEV_CLAIM_READ_MANY_WRITE_ONE, NULL, &claim_owner);
    }
    if (rc != 0) {
        fprintf(stderr, "Cannot exclusively claim AIO fixture: %d\n", rc);
        stop_harness(h, 1);
        return;
    }
    h->bdev = spdk_bdev_desc_get_bdev(h->desc);
    h->channel = spdk_bdev_get_io_channel(h->desc);
    if (h->channel == NULL || spdk_bdev_get_block_size(h->bdev) != IO_BYTES ||
        spdk_bdev_get_num_blocks(h->bdev) != IMAGE_BYTES / IO_BYTES ||
        spdk_bdev_get_md_size(h->bdev) != 0 || spdk_bdev_is_zoned(h->bdev)) {
        fprintf(stderr, "Unsupported AIO fixture geometry\n");
        stop_harness(h, 1);
        return;
    }
    geometry.member_bytes = IMAGE_BYTES;
    geometry.logical_sector_bytes = IO_BYTES;
    geometry.physical_sector_bytes = spdk_bdev_get_physical_block_size(h->bdev);
    /* The backend owns aligned DMA buffers; caller buffers need no alignment. */
    geometry.buffer_alignment = 1;
    geometry.max_transfer_bytes = IO_BYTES;
    memcpy(geometry.identity, h->fixture_id, sizeof(geometry.identity));
    geometry.supports_flush = spdk_bdev_io_type_supported(h->bdev, SPDK_BDEV_IO_TYPE_FLUSH);
    geometry.exclusively_owned = true;
    status = ls_volume_open(&h->volume, &geometry, h->fixture_id, &backend);
    if (status != LS_OK) {
        fprintf(stderr, "Volume open failed: %s\n", ls_status_string(status));
        stop_harness(h, 1);
        return;
    }
    if (h->command != NULL) {
        object_start(h->command, &h->volume, stop_object, h);
        return;
    }
    /* Rejected ranges must not reach SPDK or mutate even a single byte. */
    if (ls_volume_write(&h->volume, h->volume.capacity_blocks, 1, h->bytes,
                        sizeof(h->bytes), completed, h) != LS_ERR_RANGE ||
        ls_volume_write(&h->volume, UINT64_MAX, 2, h->bytes,
                        sizeof(h->bytes), completed, h) == LS_OK || h->submissions != 0) {
        fprintf(stderr, "Invalid range reached backend\n");
        stop_harness(h, 1);
        return;
    }
    advance(h);
}

static void start_harness(void *context)
{
    struct harness *h = context;
    char fd_path[64];
    int rc;
    if (h->cancelled || h->stopping) {
        stop_harness(h, 1);
        return;
    }
    h->thread = spdk_get_thread();
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", h->image_fd);
    rc = create_aio_bdev(BDEV_NAME, fd_path, IO_BYTES, false, false, NULL, false);
    if (rc == 0) {
        rc = spdk_bdev_wait_for_examine(open_harness, h);
    }
    if (rc != 0) {
        fprintf(stderr, "Cannot create or examine AIO fixture: %d\n", rc);
        stop_harness(h, 1);
    }
}

static int decimal_value(const char *text, uintmax_t *result)
{
    uintmax_t value = 0;
    const unsigned char *p = (const unsigned char *)text;
    if (*p == '\0') {
        return -1;
    }
    for (; *p != '\0'; ++p) {
        unsigned digit;
        if (*p < '0' || *p > '9') {
            return -1;
        }
        digit = (unsigned)(*p - '0');
        if (value > (UINTMAX_MAX - digit) / 10) {
            return -1;
        }
        value = value * 10 + digit;
    }
    *result = value;
    return 0;
}

static int bind_fixture(const char *image, const char *manifest, const char *expected,
                        const char *volume_id)
{
    struct stat st;
    uintmax_t device, inode, size;
    char id[33], uuid[33], tail, device_text[32], inode_text[32], size_text[32];
    FILE *file;
    int fd = open(manifest, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink != 1 || (st.st_mode & 0077) != 0 || st.st_size > 256) {
        close(fd);
        return -1;
    }
    file = fdopen(fd, "r");
    if (file == NULL) {
        close(fd);
        return -1;
    }
    /* Distinct manifests prevent the block smoke writer from using an object
     * fixture. The expected member and volume IDs come from the caller. */
    bool valid;
    if (volume_id != NULL) {
        valid = fscanf(file, "LEAFSTOR-OBJECT-1 %31s %31s %31s %32s %32s",
                       device_text, inode_text, size_text, id, uuid) == 5 &&
                strcmp(uuid, volume_id) == 0;
    } else {
        valid = fscanf(file, "LEAFSTOR-IMAGE-1 %31s %31s %31s %32s",
                       device_text, inode_text, size_text, id) == 4;
    }
    if (!valid || fscanf(file, " %c", &tail) != EOF || ferror(file) ||
        strcmp(id, expected) != 0 || !image_hex(id, app.fixture_id, sizeof(app.fixture_id)) ||
        decimal_value(device_text, &device) != 0 || decimal_value(inode_text, &inode) != 0 ||
        decimal_value(size_text, &size) != 0 || size != IMAGE_BYTES) {
        fclose(file);
        return -1;
    }
    fclose(file);
    app.image_fd = open(image, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (app.image_fd < 0) {
        return -1;
    }
    if (fstat(app.image_fd, &app.identity) != 0 || !S_ISREG(app.identity.st_mode) ||
        app.identity.st_uid != geteuid() || app.identity.st_nlink != 1 ||
        (app.identity.st_mode & 0077) != 0 ||
        (uintmax_t)app.identity.st_dev != device || (uintmax_t)app.identity.st_ino != inode ||
        app.identity.st_size < 0 || (uintmax_t)app.identity.st_size != size ||
        flock(app.image_fd, LOCK_EX | LOCK_NB) != 0 || !identity_matches(&app)) {
        close(app.image_fd);
        app.image_fd = -1;
        return -1;
    }
    return 0;
}

static int run_harness(void)
{
    struct spdk_app_opts opts;
    struct spdk_iobuf_opts iobuf_opts = {0};
    struct spdk_bdev_opts bdev_opts = {0};
    cpu_set_t allowed;
    char core_list[32];
    size_t core;
    int result;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        return 2;
    }
    for (core = 0; core < CPU_SETSIZE && !CPU_ISSET(core, &allowed); ++core) {
    }
    if (core == CPU_SETSIZE) {
        return 2;
    }
    snprintf(core_list, sizeof(core_list), "[%zu]", core);
    spdk_app_opts_init(&opts, sizeof(opts));
    opts.name = "leafstor_spdk_image";
    opts.reactor_mask = core_list;
    opts.no_pci = true;
    opts.no_huge = true;
    opts.mem_size = 128;
    opts.rpc_addr = NULL;
    opts.num_entries = 0;
    opts.enable_coredump = false;
    opts.shutdown_cb = shutdown_requested;
    /* One outstanding 4 KiB request needs no production-sized pools. */
    spdk_iobuf_get_opts(&iobuf_opts, sizeof(iobuf_opts));
    iobuf_opts.small_pool_count = 256;
    iobuf_opts.large_pool_count = 32;
    iobuf_opts.enable_numa = false;
    spdk_bdev_get_opts(&bdev_opts, sizeof(bdev_opts));
    /* Only the fixture's AIO bdev is needed. An automatic lvol probe can
     * hold a second writable descriptor while we claim the whole member. */
    bdev_opts.bdev_auto_examine = false;
    bdev_opts.bdev_io_pool_size = 256;
    bdev_opts.bdev_io_cache_size = 32;
    bdev_opts.iobuf_small_cache_size = 16;
    bdev_opts.iobuf_large_cache_size = 4;
    if (spdk_iobuf_set_opts(&iobuf_opts) != 0 || spdk_bdev_set_opts(&bdev_opts) != 0) {
        fprintf(stderr, "Cannot configure bounded SPDK pools\n");
        return 1;
    }
    result = spdk_app_start(&opts, start_harness, &app);
    spdk_app_fini();
    return result == 0 ? 0 : (app.command_result != 0 ? app.command_result : 1);
}

int main(int argc, char **argv)
{
    static struct object_command command;
    FILE *output = NULL;
    if (argc == 5 && (strcmp(argv[4], "write") == 0 || strcmp(argv[4], "verify") == 0)) {
        app.step = strcmp(argv[4], "write") == 0 ? WRITE_FIRST : READ_FIRST;
    } else if (argc >= 6 && object_parse(&command, argc - 4, argv + 4)) {
        app.command = &command;
    } else {
        fprintf(stderr, "Usage: %s IMAGE MANIFEST FIXTURE_HEX "
                "{ write | verify | init UUID_HEX | create UUID_HEX BUCKET | "
                "put UUID_HEX BUCKET KEY_HEX SIZE | get UUID_HEX BUCKET KEY_HEX }\n", argv[0]);
        return 2;
    }
    if (bind_fixture(argv[1], argv[2], argv[3], app.command != NULL ? argv[5] : NULL) != 0) {
        fprintf(stderr, "Fixture identity, regular-file permissions, or exclusive lock rejected\n");
        return 2;
    }
    /* Isolate raw GET output from framework messages and write it only after
     * the event loop exits. A blocked reader cannot stall the storage thread. */
    if (app.command != NULL && command.request.op == LS_OBJ_GET) {
        int fd = dup(STDOUT_FILENO);
        if (fd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0 ||
            (output = fdopen(fd, "wb")) == NULL) {
            if (fd >= 0) {
                close(fd);
            }
            close(app.image_fd);
            return 1;
        }
    }
    int result = run_harness();
    close(app.image_fd);
    if (output != NULL) {
        if (result == 0 && fwrite(command.body, 1, command.bytes, output) != command.bytes) {
            result = 1;
        }
        if (fclose(output) != 0) {
            result = 1;
        }
    }
    return result;
}
