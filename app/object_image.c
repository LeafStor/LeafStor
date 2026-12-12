/* SPDX-License-Identifier: Apache-2.0 */
/* Local disposable-image commands. Only the volume interface performs I/O. */
#include "object_image.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool image_hex(const char *text, uint8_t *bytes, size_t length)
{
    if (length == 0 || length > SIZE_MAX / 2 || strlen(text) != 2 * length) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        int hi = nibble(text[2 * i]);
        int lo = nibble(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        bytes[i] = (uint8_t)(hi * 16 + lo);
    }
    return true;
}

/* Consume stdin before the event loop starts. Reject the entire PUT unless
 * the declared and actual byte counts agree, including the zero-byte case. */
static bool read_body(struct object_command *cmd, const char *size)
{
    size_t length = 0;
    if (*size == '\0') {
        return false;
    }
    for (; *size != '\0'; ++size) {
        if (*size < '0' || *size > '9') {
            return false;
        }
        length = length * 10 + (size_t)(*size - '0');
        if (length > LS_VALUE_MAX) {
            return false;
        }
    }
    if (fread(cmd->body, 1, length, stdin) != length || fgetc(stdin) != EOF ||
        ferror(stdin)) {
        fprintf(stderr, "PUT input length mismatch or read failure\n");
        return false;
    }
    cmd->request.body = cmd->body;
    cmd->request.body_len = length;
    cmd->request.size = length;
    return true;
}

bool object_parse(struct object_command *cmd, int argc, char **argv)
{
    struct ls_object_request *req = &cmd->request;
    if (argc < 2 || !image_hex(argv[1], cmd->uuid, sizeof(cmd->uuid))) {
        return false;
    }
    if (argc == 2 && strcmp(argv[0], "init") == 0) {
        req->op = LS_OBJ_INIT;
        return true;
    }
    if (argc < 3) {
        return false;
    }
    req->bucket = argv[2];
    if (argc == 3 && strcmp(argv[0], "create") == 0) {
        req->op = LS_OBJ_CREATE;
        return true;
    }
    if (argc < 4) {
        return false;
    }
    req->key_len = strlen(argv[3]) / 2;
    if (req->key_len > LS_KEY_MAX || !image_hex(argv[3], cmd->key, req->key_len)) {
        return false;
    }
    req->key = cmd->key;
    if (argc == 4 && strcmp(argv[0], "get") == 0) {
        req->op = LS_OBJ_GET;
        req->out = cmd->body;
        req->out_capacity = sizeof(cmd->body);
        return true;
    }
    if (argc == 5 && strcmp(argv[0], "put") == 0) {
        req->op = LS_OBJ_PUT;
        return read_body(cmd, argv[4]);
    }
    return false;
}

static void finished(void *context, enum ls_object_status status, size_t bytes)
{
    struct object_command *cmd = context;
    uint64_t generation = ls_store_generation(cmd->store);
    bool read_only = ls_store_read_only(cmd->store);
    int result = 0;

    if (ls_store_destroy(cmd->store) != LS_OBJ_OK) {
        fprintf(stderr, "Object store still busy\n");
        result = 1;
    } else if (status != LS_OBJ_OK) {
        fprintf(stderr, "Object error: %s\n", ls_object_status_string(status));
        switch (status) {
        case LS_OBJ_NOT_FOUND: result = 3; break;
        case LS_OBJ_IDENTITY: result = 4; break;
        case LS_OBJ_NOT_EMPTY: result = 5; break;
        case LS_OBJ_CORRUPT: result = 6; break;
        default: result = 1; break;
        }
    } else if (bytes > sizeof(cmd->body) ||
               (cmd->request.op != LS_OBJ_GET && bytes != cmd->request.size)) {
        fprintf(stderr, "Unexpected object completion length\n");
        result = 1;
    } else {
        cmd->bytes = bytes;
        fprintf(stderr, "LeafStor object generation=%" PRIu64 " bytes=%zu read_only=%d\n",
                generation, bytes, (int)read_only);
    }
    cmd->stop(cmd->context, result);
}

static void opened(void *context, enum ls_object_status status, size_t bytes)
{
    struct object_command *cmd = context;
    if (status == LS_OBJ_OK && bytes == 0) {
        status = ls_object_submit(cmd->store, &cmd->request, finished, cmd);
        if (status == LS_OBJ_OK) {
            return;
        }
    } else if (status == LS_OBJ_OK) {
        status = LS_OBJ_IO;
    }
    finished(cmd, status, 0);
}

void object_start(struct object_command *cmd, struct ls_volume *volume,
                  void (*stop)(void *, int), void *context)
{
    static const struct ls_object_request reopen = { .op = LS_OBJ_OPEN };
    bool init = cmd->request.op == LS_OBJ_INIT;
    cmd->store = ls_store_create(volume, cmd->uuid);
    if (cmd->store == NULL) {
        fprintf(stderr, "Failed to bind object store\n");
        stop(context, 1);
        return;
    }
    cmd->stop = stop;
    cmd->context = context;
    enum ls_object_status status = ls_object_submit(cmd->store, init ? &cmd->request : &reopen,
                                                    init ? finished : opened, cmd);
    if (status != LS_OBJ_OK) {
        finished(cmd, status, 0);
    }
}
