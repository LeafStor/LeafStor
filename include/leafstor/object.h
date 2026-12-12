/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LEAFSTOR_OBJECT_H
#define LEAFSTOR_OBJECT_H

#include "leafstor/block.h"

#define LS_BUCKET_MAX 63u
#define LS_KEY_MAX 1024u
#define LS_VALUE_MAX 1048576u
#define LS_UUID_BYTES 16u

enum ls_object_status {
    LS_OBJ_OK = 0, LS_OBJ_INVALID, LS_OBJ_BUSY, LS_OBJ_CLOSED,
    LS_OBJ_NOT_EMPTY, LS_OBJ_NOT_FOUND, LS_OBJ_EXISTS, LS_OBJ_TOO_LARGE,
    LS_OBJ_LENGTH, LS_OBJ_FULL, LS_OBJ_NO_SPACE, LS_OBJ_NO_MEMORY,
    LS_OBJ_CORRUPT, LS_OBJ_IDENTITY, LS_OBJ_UNSUPPORTED, LS_OBJ_IO,
    LS_OBJ_UNKNOWN, LS_OBJ_READ_ONLY
};

enum ls_object_op { LS_OBJ_INIT, LS_OBJ_OPEN, LS_OBJ_CREATE, LS_OBJ_PUT, LS_OBJ_GET };

struct ls_object_request {
    enum ls_object_op op;
    const char *bucket;        /* CREATE, PUT, GET. NUL-terminated ASCII. */
    const uint8_t *key;        /* PUT and GET. Length-delimited UTF-8. */
    size_t key_len;
    const void *body;          /* PUT. Must supply exactly size logical bytes. */
    size_t body_len;
    uint64_t size;
    void *out;                 /* GET. Copied only after checksum verification. */
    size_t out_capacity;
};

struct ls_store;
typedef void (*ls_object_completion)(void *context, enum ls_object_status status,
                                     size_t bytes);

/* Bind a verified open volume to its expected UUID. The caller owns the volume
 * and grants the store exclusive use until destroy. INIT requires a blank volume
 * and a caller-generated nonzero random UUID. OPEN never writes. A single valid
 * slot permits read-only access. The first mutation after OPEN requires a
 * volume flush that also stabilizes any cached writes from the prior binding. */
struct ls_store *ls_store_create(struct ls_volume *volume, const uint8_t *uuid);
enum ls_object_status ls_store_destroy(struct ls_store *store);
uint64_t ls_store_generation(const struct ls_store *store);
bool ls_store_read_only(const struct ls_store *store);

/* Serialized on the volume owner thread. Non-OK return means no callback.
 * On acceptance, retain the buffers through one deferred callback. Success
 * reports the logical byte count for PUT/GET and zero for other operations.
 * After an I/O error, metadata corruption or unknown outcome, destroy the store
 * and reopen through recovery. A failed GET never exposes a partial payload. */
enum ls_object_status ls_object_submit(struct ls_store *store,
                                       const struct ls_object_request *request,
                                       ls_object_completion done, void *context);
const char *ls_object_status_string(enum ls_object_status status);

#endif
