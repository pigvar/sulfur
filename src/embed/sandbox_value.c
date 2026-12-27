#include <sulfur/embed/sandbox.h>

#include "embed_internal.h"
#include "src/sandbox/transport.h"

#include <stdlib.h>
#include <string.h>

sulfur_status embed_sandbox_encode_packet(const sulfur_embed_value *value, const sulfur_embed_value_limits *limits,
    void *data, size_t capacity, size_t *size)
{
    if (data == NULL) return SULFUR_STATUS_INVALID_ARGUMENT;
    return embed_value_encode(value, limits, data, capacity, size, NULL, NULL);
}

sulfur_status embed_sandbox_decode_packet(const void *data, size_t size, const sulfur_embed_value_limits *limits,
    sulfur_embed_value *value)
{
    if (value == NULL) return SULFUR_STATUS_INVALID_ARGUMENT;
    sulfur_embed_value decoded = {0};
    const sulfur_status status = embed_value_decode(data, size, limits, &decoded, NULL, NULL);
    if (status == SULFUR_STATUS_SUCCESS) *value = decoded;
    return status;
}

sulfur_status sulfur_embed_sandbox_encode(const sulfur_embed_value *value, void *data, size_t capacity, size_t *size)
{
    const sulfur_status status = embed_sandbox_encode_packet(value, NULL, data, capacity, size);
    if (status == SULFUR_STATUS_INVALID_RANGE) *size = 0;
    return status;
}

sulfur_status sulfur_embed_sandbox_decode(const void *data, size_t size, sulfur_embed_value *value)
{
    return embed_sandbox_decode_packet(data, size, NULL, value);
}

sulfur_status embed_sandbox_submit_packet(sulfur_sandbox *sandbox, const sulfur_embed_value *request,
    embed_encode_callable callable, void *user)
{
    unsigned char bytes[SULFUR_SANDBOX_PACKET_BYTES];
    size_t size = 0;
    sulfur_embed_value_limits limits;
    sandbox_value_limits(sandbox, &limits);
    sulfur_status status = embed_value_encode(request, &limits, bytes, sizeof(bytes), &size, callable, user);
    if (status == SULFUR_STATUS_SUCCESS) return sulfur_sandbox_submit(sandbox, bytes, size);
    if (status != SULFUR_STATUS_INVALID_RANGE || size <= sizeof(bytes)) return status;
    void *payload = malloc(size);
    if (payload == NULL) return SULFUR_STATUS_ALLOCATION_FAILED;
    status = embed_value_encode(request, &limits, payload, size, &size, callable, user);
    if (status == SULFUR_STATUS_SUCCESS) status = sulfur_sandbox_submit(sandbox, payload, size);
    free(payload);
    return status;
}

sulfur_status sulfur_embed_sandbox_submit(sulfur_sandbox *sandbox, const sulfur_embed_value *request)
{
    return embed_sandbox_submit_packet(sandbox, request, NULL, NULL);
}

sulfur_status sulfur_embed_sandbox_take_reply(sulfur_sandbox *sandbox, sulfur_status *operation, sulfur_embed_value *value)
{
    if (operation == NULL || value == NULL) {
        return SULFUR_STATUS_INVALID_ARGUMENT;
    }
    sulfur_sandbox_reply reply;
    const sulfur_status status = sulfur_sandbox_take_reply(sandbox, &reply);
    if (status != SULFUR_STATUS_SUCCESS) {
        return status;
    }
    *operation = reply.status;
    if (reply.size == 0) {
        *value = (sulfur_embed_value){0};
        return SULFUR_STATUS_SUCCESS;
    }
    sulfur_embed_value_limits limits;
    sandbox_value_limits(sandbox, &limits);
    return embed_sandbox_decode_packet(reply.data, reply.size, &limits, value);
}

static void decode_diagnostic(const void *data, size_t size, const sulfur_embed_value_limits *limits,
    sulfur_embed_diagnostic *diagnostic)
{
    sulfur_embed_value decoded = {0};
    if (embed_sandbox_decode_packet(data, size, limits, &decoded) == SULFUR_STATUS_SUCCESS &&
        decoded.kind == SULFUR_EMBED_ARRAY && decoded.as.array.count == 4) {
        const sulfur_embed_value *fields = decoded.as.array.items;
        if (fields[0].kind == SULFUR_EMBED_U64 && fields[1].kind == SULFUR_EMBED_I64 &&
            fields[2].kind == SULFUR_EMBED_STRING && fields[3].kind == SULFUR_EMBED_STRING) {
            diagnostic->kind = (sulfur_embed_error_kind)fields[0].as.u64;
            diagnostic->native_code = fields[1].as.i64;
            const size_t msg_len = fields[2].as.string.size < sizeof(diagnostic->message) - 1 ?
                fields[2].as.string.size : sizeof(diagnostic->message) - 1;
            const size_t det_len = fields[3].as.string.size < sizeof(diagnostic->detail) - 1 ?
                fields[3].as.string.size : sizeof(diagnostic->detail) - 1;
            if (msg_len != 0) {
                memcpy(diagnostic->message, fields[2].as.string.data, msg_len);
            }
            diagnostic->message[msg_len] = '\0';
            if (det_len != 0) {
                memcpy(diagnostic->detail, fields[3].as.string.data, det_len);
            }
            diagnostic->detail[det_len] = '\0';
        }
    }
    sulfur_embed_value_release(&decoded);
}

#ifndef _WIN32
sulfur_status embed_sandbox_worker_call(sulfur_sandbox_worker *worker, const char *name,
    const sulfur_embed_value *arguments, size_t count, sulfur_embed_value *result,
    sulfur_embed_diagnostic *diagnostic)
{
    if (diagnostic != NULL) {
        *diagnostic = (sulfur_embed_diagnostic){0};
    }
    if (worker == NULL || name == NULL || result == NULL) {
        return SULFUR_STATUS_INVALID_ARGUMENT;
    }
    const sulfur_embed_value fields[] = {
        {.kind = SULFUR_EMBED_STRING, .as.string = {name, strlen(name)}},
        {.kind = SULFUR_EMBED_ARRAY, .as.array = {arguments, count}},
    };
    const sulfur_embed_value request = {.kind = SULFUR_EMBED_ARRAY, .as.array = {fields, 2}};
    unsigned char bytes[SULFUR_SANDBOX_PACKET_BYTES];
    void *encoded = bytes;
    size_t size;
    sulfur_embed_value_limits limits;
    sandbox_worker_value_limits(worker, &limits);
    sulfur_status status = embed_sandbox_encode_packet(&request, &limits, bytes, sizeof(bytes), &size);
    if (status == SULFUR_STATUS_INVALID_RANGE && size > sizeof(bytes)) {
        encoded = malloc(size);
        status = encoded == NULL ? SULFUR_STATUS_ALLOCATION_FAILED :
            embed_sandbox_encode_packet(&request, &limits, encoded, size, &size);
    }
    void *reply = NULL;
    if (status == SULFUR_STATUS_SUCCESS) {
        status = sandbox_worker_call_payload(worker, encoded, size, &reply, &size);
    }
    if (encoded != bytes) {
        free(encoded);
    }
    if (status == SULFUR_STATUS_SUCCESS) {
        status = embed_sandbox_decode_packet(reply, size, &limits, result);
    } else if (diagnostic != NULL && reply != NULL && size != 0) {
        decode_diagnostic(reply, size, &limits, diagnostic);
    }
    free(reply);
    return status;
}

sulfur_status sulfur_embed_sandbox_worker_call(sulfur_sandbox_worker *worker, const char *name,
    const sulfur_embed_value *arguments, size_t count, sulfur_embed_value *result)
{
    return embed_sandbox_worker_call(worker, name, arguments, count, result, NULL);
}
#endif
