/* SPDX-License-Identifier: Apache-2.0 */
#include "sim.h"

#include <stdlib.h>
#include <string.h>

bool sim_init(struct sim_device *sim, size_t member_bytes)
{
    memset(sim, 0, sizeof(*sim));
    sim->volatile_bytes = calloc(1, member_bytes);
    sim->durable_bytes = calloc(1, member_bytes);
    if (sim->volatile_bytes == NULL || sim->durable_bytes == NULL) {
        sim_destroy(sim);
        return false;
    }
    sim->member_bytes = member_bytes;
    return true;
}

void sim_destroy(struct sim_device *sim)
{
    free(sim->volatile_bytes);
    free(sim->durable_bytes);
    memset(sim, 0, sizeof(*sim));
}

static enum ls_status sim_submit(void *context, enum ls_operation operation,
                                 uint64_t offset, uint64_t length, void *buffer,
                                 ls_backend_completion completion,
                                 void *completion_context)
{
    struct sim_device *sim = context;
    enum sim_fault fault;

    if (sim->pending)
        return LS_ERR_BUSY;
    if (completion == NULL || operation > LS_FLUSH || length == 0 ||
        offset > sim->member_bytes || length > sim->member_bytes - offset ||
        (operation != LS_FLUSH && buffer == NULL) ||
        (operation == LS_FLUSH && buffer != NULL))
        return LS_ERR_ARGUMENT;
    if (sim->trace_count == SIM_TRACE_CAPACITY)
        return LS_ERR_NOMEM;

    sim->submissions++;
    sim->request = (struct sim_trace){operation, offset, length, buffer};
    sim->trace[sim->trace_count++] = sim->request;
    fault = sim->submissions == sim->fault_submission ? sim->fault : SIM_FAULT_NONE;
    if (fault == SIM_FAULT_REJECT)
        return LS_ERR_IO;
    sim->request_fault = fault;
    sim->request_fault_bytes = sim->fault_bytes;
    sim->completion = completion;
    sim->completion_context = completion_context;
    sim->pending = true;
    return LS_OK;
}

struct ls_backend sim_backend(struct sim_device *sim)
{
    return (struct ls_backend){sim, sim_submit};
}

void sim_fault_at(struct sim_device *sim, size_t submission,
                  enum sim_fault fault, uint64_t bytes)
{
    sim->fault_submission = submission;
    sim->fault = fault;
    sim->fault_bytes = bytes;
}

bool sim_pump(struct sim_device *sim)
{
    struct sim_trace request;
    ls_backend_completion completion;
    void *context;
    uint64_t transferred;
    enum ls_status status = LS_OK;

    if (!sim->pending)
        return false;
    request = sim->request;
    completion = sim->completion;
    context = sim->completion_context;
    transferred = request.length;

    if (sim->request_fault == SIM_FAULT_IO) {
        status = LS_ERR_IO;
        transferred = 0;
    } else if (request.operation == LS_FLUSH) {
        size_t bytes = sim->member_bytes;
        if (sim->request_fault == SIM_FAULT_FLUSH_PREFIX) {
            bytes = sim->request_fault_bytes < sim->member_bytes ?
                    (size_t)sim->request_fault_bytes : sim->member_bytes;
            status = LS_ERR_IO;
        }
        memcpy(sim->durable_bytes, sim->volatile_bytes, bytes);
        transferred = 0;
    } else {
        if (sim->request_fault == SIM_FAULT_SHORT)
            transferred = sim->request_fault_bytes < request.length ?
                          sim->request_fault_bytes : request.length - 1;
        if (request.operation == LS_READ)
            memcpy(request.buffer, sim->volatile_bytes + request.offset,
                   (size_t)transferred);
        else
            memcpy(sim->volatile_bytes + request.offset, request.buffer,
                   (size_t)transferred);
    }

    /* Clear before calling out: callbacks may queue another transfer or free
     * their buffer. No buffer or caller context is accessed after completion. */
    sim->pending = false;
    sim->request.buffer = NULL;
    sim->completion = NULL;
    sim->completion_context = NULL;
    sim->callbacks++;
    completion(context, status, transferred);
    return true;
}

void sim_crash(struct sim_device *sim)
{
    sim->pending = false;
    sim->request.buffer = NULL;
    sim->completion = NULL;
    sim->completion_context = NULL;
    memcpy(sim->volatile_bytes, sim->durable_bytes, sim->member_bytes);
}
