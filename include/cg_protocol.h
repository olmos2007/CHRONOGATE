/*
 * CHRONOGATE wire protocol (same-host QNX IPC, native ABI pinned by static asserts).
 *
 * Every request starts with cg_message_header_wire_t (24 bytes).
 * Every reply starts with cg_reply_header_wire_t (16 bytes).
 * Request IDs 0x4001..0x4005, reply IDs 0x4101..0x4105 - all above QNX _IO_MAX.
 *
 * Header field rules per request (enforced by cg_validate_request):
 *   HELLO        total_bytes = 72   frame_count = 0      frame_bytes = 0
 *   FRAME_BATCH  total_bytes = 40 + n*48, frame_count = n (1..CG_MAX_BATCH), frame_bytes = 48
 *   GET_STATS    total_bytes = 24   frame_count = 0      frame_bytes = 0
 *   FLUSH        total_bytes = 24   frame_count = 0      frame_bytes = 0
 *   SHUTDOWN     total_bytes = 24   frame_count = 0      frame_bytes = 0
 *   header.flags must be 0 (reserved).
 *
 * Reply length contract (protocol 2): the server calls MsgReply(rcvid, reply_len, &reply, reply_len),
 * so MsgSend() returns the number of reply bytes the server sent. The client accepts a reply only if
 * that value, header.total_bytes and the expected size are all equal. Errors still use MsgError().
 *
 * Protocol 3 (Swiss-clock review):
 *   P0-10 HELLO carries the client's canonical config digest (cg_config_digest); the server answers
 *         CONFIG_MISMATCH and opens no session if it differs from its own; HELLO_ACK returns the
 *         server's digest and the client checks it too. No data is sent under different rules.
 *   P1-04 FRAME_BATCH carries request_id (client-assigned, from 1, the same for every attempt of one
 *         logical batch) and attempt (1, 2, ... after BUSY); BATCH_ACK echoes both. Logs correlate by
 *         (request_id, attempt), never by timestamps. The server refuses a request_id that goes
 *         backwards (EINVAL) and a second commit of a request_id it already accepted (DUPLICATE):
 *         a batch with an unknown outcome is never committed twice.
 *
 * This is NOT a file format: replay files are CSV (see replay/cg_scenario_io.c).
 */
#ifndef CG_PROTOCOL_H
#define CG_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define CG_WIRE_MAGIC          0x43475231u /* "CGR1" */
#define CG_SCHEMA_VERSION      1u
#define CG_PROTOCOL_VERSION    3u /* 2: reply length in MsgReply status, FLUSH flags;
                                     3: config digest in HELLO, request_id/attempt in batches */
#define CG_DIGEST_BYTES        32u

#define CG_MSG_HELLO           0x4001u
#define CG_MSG_FRAME_BATCH     0x4002u
#define CG_MSG_GET_STATS       0x4003u
#define CG_MSG_FLUSH           0x4004u
#define CG_MSG_SHUTDOWN        0x4005u

#define CG_REPLY_HELLO_ACK     0x4101u
#define CG_REPLY_BATCH_ACK     0x4102u
#define CG_REPLY_STATS         0x4103u
#define CG_REPLY_FLUSH_ACK     0x4104u
#define CG_REPLY_SHUTDOWN_ACK  0x4105u

/* Application-level status (transport errors go through MsgError/errno). */
#define CG_STATUS_OK           0u
#define CG_STATUS_BAD_VERSION  1u
#define CG_STATUS_BUSY         2u /* backpressure: NO frame of the batch was accepted */
#define CG_STATUS_FORBIDDEN    3u /* no session / other client / SHUTDOWN disabled */
#define CG_STATUS_INTERNAL     4u
#define CG_STATUS_CONFIG_MISMATCH 5u /* HELLO: the client's config digest differs: no session */
#define CG_STATUS_DUPLICATE    6u /* FRAME_BATCH: this request_id was already committed: not ingested */

#define CG_MAX_BATCH           32u

/* Frame flags: none defined in schema 1; any set bit is a protocol error. */
#define CG_FRAME_FLAGS_KNOWN   0x00000000u

/* HELLO capability bits (informational in schema 1). */
#define CG_CAP_DEMO_SHUTDOWN   0x00000001u

/* ---------------- requests ---------------- */

typedef struct {
    uint16_t message_type;   /* offset 0; application IDs > _IO_MAX */
    uint16_t schema_version; /* offset 2 */
    uint32_t magic;          /* offset 4 */
    uint32_t total_bytes;    /* offset 8 */
    uint32_t frame_count;    /* offset 12 */
    uint32_t frame_bytes;    /* offset 16 */
    uint32_t flags;          /* offset 20; must be 0 */
} cg_message_header_wire_t;

typedef struct {
    uint32_t source_id;                /* offset 0 */
    uint32_t clock_domain_id;          /* offset 4 */
    uint32_t flags;                    /* offset 8 */
    uint32_t timestamp_uncertainty_ns; /* offset 12 */
    uint64_t source_boot_id;           /* offset 16 */
    uint64_t sequence;                 /* offset 24 */
    uint64_t capture_timestamp_raw;    /* offset 32 */
    uint32_t reserved0;                /* offset 40: must be zero */
    uint32_t reserved1;                /* offset 44: must be zero */
} cg_frame_wire_t;

typedef struct {
    uint64_t request_id;   /* offset 0: >= 1, same for every attempt of one logical batch */
    uint32_t attempt;      /* offset 8: 1 = first send, then 2, 3, ... after BUSY */
    uint32_t reserved0;    /* offset 12: must be zero */
} cg_batch_info_wire_t;

typedef struct {
    cg_message_header_wire_t header;      /* 0 */
    cg_batch_info_wire_t info;            /* 24 */
    cg_frame_wire_t frames[CG_MAX_BATCH]; /* 40 */
} cg_frame_batch_wire_t;

typedef struct {
    uint32_t min_protocol_version; /* offset 0 */
    uint32_t max_protocol_version; /* offset 4 */
    uint32_t client_capabilities;  /* offset 8 */
    uint32_t reserved0;            /* offset 12: must be zero */
    uint8_t  config_digest[CG_DIGEST_BYTES]; /* offset 16: cg_config_digest of the client's config */
} cg_hello_request_wire_t;

typedef struct {
    cg_message_header_wire_t header; /* 0..23 */
    cg_hello_request_wire_t hello;   /* 24..71 */
} cg_hello_msg_wire_t;

/* GET_STATS / FLUSH / SHUTDOWN carry only the header. */
typedef struct {
    cg_message_header_wire_t header;
} cg_control_msg_wire_t;

/* ---------------- replies ---------------- */

typedef struct {
    uint16_t message_type;   /* offset 0 */
    uint16_t schema_version; /* offset 2 */
    uint32_t status;         /* offset 4 */
    uint32_t total_bytes;    /* offset 8 */
    uint32_t reserved0;      /* offset 12 */
} cg_reply_header_wire_t;

typedef struct {
    cg_reply_header_wire_t header;
    uint32_t negotiated_version; /* 16 */
    uint32_t max_batch;          /* 20 */
    uint32_t max_wire_bytes;     /* 24 */
    uint32_t capabilities;       /* 28 */
    uint8_t  config_digest[CG_DIGEST_BYTES]; /* 32: the server's */
} cg_hello_ack_wire_t;

typedef struct {
    cg_reply_header_wire_t header;
    uint32_t accepted_frames;    /* 16 */
    uint32_t rejected_frames;    /* 20: semantically invalid frames only */
    uint32_t queue_depth;        /* 24 */
    uint32_t queue_capacity;     /* 28 */
    uint64_t core_processing_ns; /* 32 */
    uint64_t server_receive_ns;  /* 40: CLOCK_MONOTONIC arrival stamp (a measurement, not a key) */
    uint64_t request_id;         /* 48: echo */
    uint32_t attempt;            /* 56: echo */
    uint32_t reserved1;          /* 60 */
} cg_batch_ack_wire_t;

typedef struct {
    cg_reply_header_wire_t header;
    uint64_t batches_received;   /* 16 */
    uint64_t frames_received;    /* 24 */
    uint64_t frames_rejected;    /* 32 */
    uint64_t anomalies_total;    /* 40 */
    uint32_t queue_depth;        /* 48: buffered member samples */
    uint32_t queue_capacity;     /* 52 */
    uint32_t state_flags;        /* 56 */
    uint32_t pending_windows;    /* 60: open alignment windows */
} cg_stats_reply_wire_t;

typedef struct {
    cg_reply_header_wire_t header;
    uint32_t windows_closed;     /* 16 */
    uint32_t windows_timed_out;  /* 20 */
    uint32_t events_emitted;     /* 24 */
    uint32_t flush_flags;        /* 28: CG_FLUSH_* */
} cg_flush_ack_wire_t;

typedef struct {
    cg_reply_header_wire_t header;
    uint32_t server_state;       /* 16 */
    uint32_t reserved0;          /* 20 */
} cg_shutdown_ack_wire_t;

/* state_flags bits in STATS_REPLY */
#define CG_STATE_SESSION_ACTIVE  0x1u
#define CG_STATE_SHUTDOWN_ALLOWED 0x2u

#define CG_STATE_KNOWN           (CG_STATE_SESSION_ACTIVE | CG_STATE_SHUTDOWN_ALLOWED)

/* flush_flags in FLUSH_ACK. CORE_DONE: windows closed and gaps confirmed in the core.
 * LOGS_DRAINED: every event so far was written and fflush()ed (handed to the OS - not fsync). */
#define CG_FLUSH_CORE_DONE       0x1u
#define CG_FLUSH_LOGS_DRAINED    0x2u
#define CG_FLUSH_KNOWN           (CG_FLUSH_CORE_DONE | CG_FLUSH_LOGS_DRAINED)

#define CG_CAP_KNOWN             CG_CAP_DEMO_SHUTDOWN

/* server_state values in SHUTDOWN_ACK */
#define CG_SERVER_RUNNING        0u
#define CG_SERVER_STOPPING       1u

#define CG_BATCH_PREFIX_BYTES (sizeof(cg_message_header_wire_t) + sizeof(cg_batch_info_wire_t))
#define CG_MAX_WIRE_BYTES (CG_BATCH_PREFIX_BYTES + CG_MAX_BATCH * sizeof(cg_frame_wire_t))

/* ---------------- ABI pins ---------------- */

_Static_assert(sizeof(cg_message_header_wire_t) == 24, "header size changed");
_Static_assert(offsetof(cg_message_header_wire_t, message_type) == 0, "type offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, schema_version) == 2, "version offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, magic) == 4, "magic offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, total_bytes) == 8, "length offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, frame_count) == 12, "count offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, frame_bytes) == 16, "stride offset changed");
_Static_assert(offsetof(cg_message_header_wire_t, flags) == 20, "flags offset changed");

_Static_assert(sizeof(cg_frame_wire_t) == 48, "frame size changed");
_Static_assert(offsetof(cg_frame_wire_t, timestamp_uncertainty_ns) == 12, "uncertainty offset changed");
_Static_assert(offsetof(cg_frame_wire_t, source_boot_id) == 16, "boot_id offset changed");
_Static_assert(offsetof(cg_frame_wire_t, sequence) == 24, "sequence offset changed");
_Static_assert(offsetof(cg_frame_wire_t, capture_timestamp_raw) == 32, "timestamp offset changed");
_Static_assert(offsetof(cg_frame_wire_t, reserved1) == 44, "reserved offset changed");

_Static_assert(sizeof(cg_batch_info_wire_t) == 16, "batch info size changed");
_Static_assert(offsetof(cg_batch_info_wire_t, attempt) == 8, "attempt offset changed");
_Static_assert(offsetof(cg_frame_batch_wire_t, info) == 24, "batch info offset changed");
_Static_assert(offsetof(cg_frame_batch_wire_t, frames) == 40, "frames offset changed");
_Static_assert(sizeof(cg_frame_batch_wire_t) == 40 + CG_MAX_BATCH * 48, "batch size changed");

_Static_assert(sizeof(cg_hello_request_wire_t) == 48, "HELLO payload size changed");
_Static_assert(offsetof(cg_hello_request_wire_t, max_protocol_version) == 4, "HELLO max version offset changed");
_Static_assert(offsetof(cg_hello_request_wire_t, config_digest) == 16, "HELLO digest offset changed");
_Static_assert(sizeof(cg_hello_msg_wire_t) == 72, "HELLO message size changed");
_Static_assert(offsetof(cg_hello_msg_wire_t, hello) == 24, "HELLO payload offset changed");
_Static_assert(sizeof(cg_control_msg_wire_t) == 24, "control message size changed");

_Static_assert(sizeof(cg_reply_header_wire_t) == 16, "reply header size changed");
_Static_assert(offsetof(cg_reply_header_wire_t, status) == 4, "reply status offset changed");
_Static_assert(offsetof(cg_reply_header_wire_t, total_bytes) == 8, "reply length offset changed");
_Static_assert(sizeof(cg_hello_ack_wire_t) == 64, "HELLO_ACK size changed");
_Static_assert(offsetof(cg_hello_ack_wire_t, config_digest) == 32, "HELLO_ACK digest offset changed");
_Static_assert(offsetof(cg_hello_ack_wire_t, negotiated_version) == 16, "HELLO_ACK payload offset changed");
_Static_assert(offsetof(cg_hello_ack_wire_t, capabilities) == 28, "HELLO_ACK capabilities offset changed");
_Static_assert(sizeof(cg_batch_ack_wire_t) == 64, "BATCH_ACK size changed");
_Static_assert(offsetof(cg_batch_ack_wire_t, request_id) == 48, "BATCH_ACK request_id offset changed");
_Static_assert(offsetof(cg_batch_ack_wire_t, attempt) == 56, "BATCH_ACK attempt offset changed");
_Static_assert(offsetof(cg_batch_ack_wire_t, accepted_frames) == 16, "BATCH_ACK accepted offset changed");
_Static_assert(offsetof(cg_batch_ack_wire_t, core_processing_ns) == 32, "BATCH_ACK timing offset changed");
_Static_assert(offsetof(cg_batch_ack_wire_t, server_receive_ns) == 40, "BATCH_ACK receive offset changed");
_Static_assert(sizeof(cg_stats_reply_wire_t) == 64, "STATS_REPLY size changed");
_Static_assert(offsetof(cg_stats_reply_wire_t, batches_received) == 16, "STATS_REPLY batches offset changed");
_Static_assert(offsetof(cg_stats_reply_wire_t, queue_depth) == 48, "STATS_REPLY queue offset changed");
_Static_assert(offsetof(cg_stats_reply_wire_t, pending_windows) == 60, "STATS_REPLY pending offset changed");
_Static_assert(sizeof(cg_flush_ack_wire_t) == 32, "FLUSH_ACK size changed");
_Static_assert(offsetof(cg_flush_ack_wire_t, events_emitted) == 24, "FLUSH_ACK events offset changed");
_Static_assert(offsetof(cg_flush_ack_wire_t, flush_flags) == 28, "FLUSH_ACK flags offset changed");
_Static_assert(sizeof(cg_shutdown_ack_wire_t) == 24, "SHUTDOWN_ACK size changed");
_Static_assert(offsetof(cg_shutdown_ack_wire_t, server_state) == 16, "SHUTDOWN_ACK state offset changed");

#endif /* CG_PROTOCOL_H */
