/* Portable request validation and command dispatch for cg_monitor.
 * The QNX layer handles MsgReceive, pulses and the system-message range (type <= _IO_MAX);
 * everything from the application header onwards lives here so it can be unit-tested on a host. */
#ifndef CG_DISPATCH_H
#define CG_DISPATCH_H

#include <stddef.h>
#include <stdint.h>

#include "cg_core.h"
#include "cg_protocol.h"

typedef uint64_t (*cg_clock_fn)(void *ctx);

typedef struct {
    cg_core_t  *core;
    cg_clock_fn clock_ns;     /* used only to time the core call */
    void       *clock_ctx;
    int         allow_shutdown;
    int         session_active;
    uint64_t    session_client;
    uint64_t    session_id;
    uint64_t    next_session_id;
    uint32_t    negotiated_version;
    uint64_t    batch_counter;
    int         dirty;        /* frames ingested since the last FLUSH */
    uint8_t     config_digest[CG_DIGEST_BYTES]; /* cg_config_digest of core->cfg (P0-10) */
    /* P1-04: request_id discipline within the session */
    int         has_request;
    uint64_t    last_request_id;
    uint32_t    last_request_status;
    uint64_t    config_mismatches;
    uint64_t    duplicate_requests;
} cg_server_t;

typedef enum {
    CG_DISPATCH_REPLY = 0,
    CG_DISPATCH_ERROR = 1
} cg_dispatch_kind_t;

typedef struct {
    cg_dispatch_kind_t kind;
    int      error;           /* errno value for MsgError when kind == CG_DISPATCH_ERROR */
    size_t   reply_len;
    int      stop;            /* SHUTDOWN accepted: stop after the reply is sent */
    uint16_t request_type;
    /* FRAME_BATCH details for the batch log */
    int      is_batch;
    uint64_t batch_id;
    uint32_t frames;
    uint32_t accepted;
    uint32_t rejected;
    uint32_t status;
    uint32_t queue_depth;
    uint32_t queue_capacity;
    uint32_t pending_windows;
    uint32_t pending_capacity;
    uint64_t core_ns;
    uint64_t request_id;      /* client's, echoed in BATCH_ACK */
    uint32_t attempt;
    /* FLUSH: the transport must drain + fflush the log, then call cg_server_finish_flush() */
    int      flush_barrier;
} cg_dispatch_result_t;

typedef union {
    cg_reply_header_wire_t header;
    cg_hello_ack_wire_t    hello;
    cg_batch_ack_wire_t    batch;
    cg_stats_reply_wire_t  stats;
    cg_flush_ack_wire_t    flush;
    cg_shutdown_ack_wire_t shutdown;
} cg_reply_buffer_t;

void cg_server_init(cg_server_t *s, cg_core_t *core, cg_clock_fn clock_ns, void *clock_ctx, int allow_shutdown);

/* Validates an application request (length, magic, schema, type, exact size, reserved fields).
 * Returns 0, EINVAL, EMSGSIZE or ENOSYS. `msg` may be unaligned. */
int cg_validate_request(const void *msg, size_t len, cg_message_header_wire_t *header_out);

void cg_server_dispatch(cg_server_t *s, const void *msg, size_t len, uint64_t client_id,
                        uint64_t arrival_ns, cg_reply_buffer_t *reply, cg_dispatch_result_t *res);
/* Completes a FLUSH_ACK after the transport's log barrier: sets CG_FLUSH_LOGS_DRAINED if logs_ok,
 * otherwise turns the reply into CG_STATUS_INTERNAL (the client must not report COMPLETE). */
void cg_server_finish_flush(cg_reply_buffer_t *reply, int logs_ok);
void cg_server_tick(cg_server_t *s, uint64_t now_ns);
void cg_server_client_disconnected(cg_server_t *s, uint64_t client_id, uint64_t now_ns);

/* Client-side helpers */
void cg_build_request_header(cg_message_header_wire_t *h, uint16_t type, uint32_t total_bytes,
                             uint32_t frame_count, uint32_t frame_bytes);
/* Returns 0 if received_len (the MsgSend() return value, see cg_protocol.h), header.total_bytes and
 * expected_size agree, and type, schema and reserved field are correct. Semantic checks per reply
 * type live in cg_client.h. */
int cg_validate_reply(const void *buf, size_t received_len, uint16_t expected_type, size_t expected_size);

#endif /* CG_DISPATCH_H */
