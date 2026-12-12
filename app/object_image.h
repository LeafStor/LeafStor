/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_OBJECT_IMAGE_H
#define LEAFSTOR_OBJECT_IMAGE_H

#include "leafstor/object.h"

/* One local command per process. The body and key outlive all callbacks. */
struct object_command {
    struct ls_object_request request;
    uint8_t uuid[LS_UUID_BYTES];
    uint8_t key[LS_KEY_MAX];
    uint8_t body[LS_VALUE_MAX];
    struct ls_store *store;
    void (*stop)(void *, int);
    void *context;
    size_t bytes;
};

bool image_hex(const char *text, uint8_t *bytes, size_t length);
bool object_parse(struct object_command *cmd, int argc, char **argv);
void object_start(struct object_command *cmd, struct ls_volume *volume,
                  void (*stop)(void *, int), void *context);

#endif
