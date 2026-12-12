/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_TEST_SIM_H
#define LEAFSTOR_TEST_SIM_H

#include "leafstor/block.h"

#define SIM_TRACE_CAPACITY 64

enum sim_fault {
    SIM_FAULT_NONE,
    SIM_FAULT_REJECT,
    SIM_FAULT_SHORT,
    SIM_FAULT_IO,
    SIM_FAULT_FLUSH_PREFIX
};

struct sim_trace {
    enum ls_operation operation;
    uint64_t offset;
    uint64_t length;
    void *buffer;
};

/* A deterministic test device, not an exhaustive power-loss model. Writes
 * complete into volatile_bytes. Successful flush copies the full member to
 * durable_bytes. The selected crash discards unflushed changes. A failed flush
 * can persist a selected member-byte prefix before reporting uncertainty. */
struct sim_device {
    unsigned char *volatile_bytes;
    unsigned char *durable_bytes;
    size_t member_bytes;
    struct sim_trace trace[SIM_TRACE_CAPACITY];
    size_t trace_count;
    size_t submissions;
    size_t callbacks;
    size_t fault_submission;
    enum sim_fault fault;
    uint64_t fault_bytes;
    bool pending;
    struct sim_trace request;
    enum sim_fault request_fault;
    uint64_t request_fault_bytes;
    ls_backend_completion completion;
    void *completion_context;
};

bool sim_init(struct sim_device *sim, size_t member_bytes);
void sim_destroy(struct sim_device *sim);
struct ls_backend sim_backend(struct sim_device *sim);
void sim_fault_at(struct sim_device *sim, size_t submission,
                  enum sim_fault fault, uint64_t bytes);
/* Complete at most one backend transfer; a split request can queue its next
 * transfer from the completion. No callback occurs without an explicit pump. */
bool sim_pump(struct sim_device *sim);
/* Simulated process loss: pending callbacks are discarded. The harness must
 * discard the associated volume and contexts before using this device again. */
void sim_crash(struct sim_device *sim);

#endif
