/* SPDX-License-Identifier: Apache-2.0 */
/* Private ABI bridge for SPDK operations not exposed by ironspdk 0.2.7.
 * No LeafStor layout, allocation or publication policy belongs here. */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include "spdk/bdev.h"
#include "spdk/bdev_module.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/thread.h"
#include "module/bdev/aio/bdev_aio.h"

struct leaf_device {
    struct spdk_bdev_desc *desc;
    struct spdk_io_channel *channel;
    struct spdk_thread *owner;
    void (*event)(void *);
    void *event_context;
};
struct leaf_geometry {
    uint64_t bytes;
    uint32_t logical;
    uint32_t physical;
    uint32_t alignment;
    uint32_t flush;
};
static struct spdk_bdev_module claim_owner = { .name = "leafstor_ironspdk" };
static volatile sig_atomic_t stopping;

static void shutdown_requested(void) { stopping = 1; }
bool leaf_app_stopping(void) { return stopping != 0; }
void leaf_app_stop(int status) { spdk_app_stop(status); }

int leaf_app_run(void (*start)(void *), void *context)
{
    struct spdk_app_opts opts;
    struct spdk_iobuf_opts iobuf = {0};
    struct spdk_bdev_opts bdev = {0};
    cpu_set_t allowed;
    char mask[32];
    size_t core;
    stopping = 0;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return -errno;
    for (core = 0; core < CPU_SETSIZE && !CPU_ISSET(core, &allowed); core++) {}
    if (core == CPU_SETSIZE) return -EINVAL;
    snprintf(mask, sizeof(mask), "[%zu]", core);
    spdk_app_opts_init(&opts, sizeof(opts));
    opts.name = "leafstor_ironspdk_image";
    opts.reactor_mask = mask;
    opts.no_pci = true;
    opts.no_huge = true;
    opts.mem_size = 128;
    opts.rpc_addr = NULL;
    opts.num_entries = 0;
    opts.enable_coredump = false;
    opts.shutdown_cb = shutdown_requested;
    spdk_iobuf_get_opts(&iobuf, sizeof(iobuf));
    iobuf.small_pool_count = 256;
    iobuf.large_pool_count = 32;
    iobuf.enable_numa = false;
    spdk_bdev_get_opts(&bdev, sizeof(bdev));
    bdev.bdev_auto_examine = false;
    bdev.bdev_io_pool_size = 256;
    bdev.bdev_io_cache_size = 32;
    bdev.iobuf_small_cache_size = 16;
    bdev.iobuf_large_cache_size = 4;
    if (spdk_iobuf_set_opts(&iobuf) || spdk_bdev_set_opts(&bdev)) return -EINVAL;
    int result = spdk_app_start(&opts, start, context);
    spdk_app_fini();
    return result;
}

int leaf_aio_create(int fd, void (*ready)(void *), void *context)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    int rc = create_aio_bdev("leafstor_disposable_image", path, 4096, false, false, NULL, false);
    if (rc != 0) return rc;
    return spdk_bdev_wait_for_examine(ready, context);
}

static void device_event(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *context)
{
    (void)type;
    (void)bdev;
    struct leaf_device *device = context;
    device->event(device->event_context);
}

int leaf_device_open(void (*event)(void *), void *context,
                     struct leaf_device **out, struct leaf_geometry *geometry)
{
    struct leaf_device *device = calloc(1, sizeof(*device));
    if (device == NULL) return -ENOMEM;
    device->owner = spdk_get_thread();
    device->event = event;
    device->event_context = context;
    int rc = spdk_bdev_open_ext("leafstor_disposable_image", false, device_event, device, &device->desc);
    if (rc == 0) rc = spdk_bdev_module_claim_bdev_desc(device->desc,
                        SPDK_BDEV_CLAIM_READ_MANY_WRITE_ONE, NULL, &claim_owner);
    if (rc == 0) {
        struct spdk_bdev *bdev = spdk_bdev_desc_get_bdev(device->desc);
        uint64_t blocks = spdk_bdev_get_num_blocks(bdev);
        geometry->logical = spdk_bdev_get_block_size(bdev);
        geometry->physical = spdk_bdev_get_physical_block_size(bdev);
        geometry->alignment = spdk_bdev_get_buf_align(bdev);
        geometry->flush = spdk_bdev_io_type_supported(bdev, SPDK_BDEV_IO_TYPE_FLUSH);
        if (geometry->logical != 4096 || blocks > UINT64_MAX / 4096 ||
            spdk_bdev_get_md_size(bdev) != 0 || spdk_bdev_is_zoned(bdev)) rc = -ENOTSUP;
        else geometry->bytes = blocks * 4096;
        if (rc == 0) {
            device->channel = spdk_bdev_get_io_channel(device->desc);
            if (device->channel == NULL) rc = -ENOMEM;
        }
    }
    if (rc != 0) {
        if (device->desc != NULL) spdk_bdev_close(device->desc);
        free(device);
        return rc;
    }
    *out = device;
    return 0;
}

void leaf_device_close(struct leaf_device *device)
{
    spdk_put_io_channel(device->channel);
    spdk_bdev_close(device->desc);
    free(device);
}

int leaf_submit(struct leaf_device *device, uint32_t operation,
                uint64_t offset, uint64_t length, void *buffer,
                spdk_bdev_io_completion_cb callback, void *context)
{
    if (spdk_get_thread() != device->owner || stopping) return -ENODEV;
    if (operation == 0) return spdk_bdev_read(device->desc, device->channel,
                                buffer, offset, length, callback, context);
    if (operation == 1) return spdk_bdev_write(device->desc, device->channel,
                                buffer, offset, length, callback, context);
    if (operation == 2) return spdk_bdev_flush(device->desc, device->channel,
                                offset, length, callback, context);
    return -EINVAL;
}
