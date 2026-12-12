#include "cg_dispatch.h"

#include <errno.h>
#include <string.h>

void cg_server_init(cg_server_t *s, cg_core_t *core, cg_clock_fn clock_ns, void *clock_ctx, int allow_shutdown)
{
    memset(s, 0, sizeof(*s));
    s->core = core;
    s->clock_ns = clock_ns;
    s->clock_ctx = clock_ctx;
    s->allow_shutdown = allow_shutdown ? 1 : 0;
    if (core != NULL) cg_config_digest(&core->cfg, s->config_digest);
}

static int control_shape_ok(const cg_message_header_wire_t *h, size_t len)
{
    return len == sizeof(cg_control_msg_wire_t) && h->frame_count == 0u && h->frame_bytes == 0u;
}

int cg_validate_request(const void *msg, size_t len, cg_message_header_wire_t *header_out)
{
    cg_message_header_wire_t h;
    const unsigned char *bytes = (const unsigned char *)msg;

    if (msg == NULL || len < sizeof(cg_message_header_wire_t)) return EINVAL;
    if (len > CG_MAX_WIRE_BYTES) return EMSGSIZE;
    memcpy(&h, msg, sizeof(h));
    if (header_out != NULL) *header_out = h;

    if (h.magic != CG_WIRE_MAGIC || h.schema_version != CG_SCHEMA_VERSION || h.flags != 0u) return EINVAL;
    if (h.total_bytes != len) return EINVAL;

    switch (h.message_type) {
    case CG_MSG_HELLO: {
        cg_hello_request_wire_t hello;
        if (len != sizeof(cg_hello_msg_wire_t) || h.frame_count != 0u || h.frame_bytes != 0u) return EINVAL;
        memcpy(&hello, bytes + offsetof(cg_hello_msg_wire_t, hello), sizeof(hello));
        if (hello.reserved0 != 0u) return EINVAL;
        return 0;
    }
    case CG_MSG_FRAME_BATCH: {
        size_t expected;
        cg_batch_info_wire_t info;
        if (h.frame_bytes != sizeof(cg_frame_wire_t)) return EINVAL;
        if (h.frame_count == 0u || h.frame_count > CG_MAX_BATCH) return EINVAL;
        /* frame_count <= 32, so this cannot overflow size_t */
        expected = CG_BATCH_PREFIX_BYTES + (size_t)h.frame_count * sizeof(cg_frame_wire_t);
        if (len != expected) return EINVAL;
        memcpy(&info, bytes + offsetof(cg_frame_batch_wire_t, info), sizeof(info));
        if (info.request_id == 0u || info.attempt == 0u || info.reserved0 != 0u) return EINVAL;
        for (uint32_t i = 0; i < h.frame_count; ++i) {
            cg_frame_wire_t f;
            memcpy(&f, bytes + CG_BATCH_PREFIX_BYTES + (size_t)i * sizeof(cg_frame_wire_t), sizeof(f));
            if (f.reserved0 != 0u || f.reserved1 != 0u) return EINVAL;
            if ((f.flags & ~CG_FRAME_FLAGS_KNOWN) != 0u) return EINVAL;
        }
        return 0;
    }
    case CG_MSG_GET_STATS:
    case CG_MSG_FLUSH:
    case CG_MSG_SHUTDOWN:
        return control_shape_ok(&h, len) ? 0 : EINVAL;
    default:
        return ENOSYS;
    }
}

static void reply_header(cg_reply_header_wire_t *h, uint16_t type, uint32_t status, size_t size)
{
    h->message_type = type;
    h->schema_version = (uint16_t)CG_SCHEMA_VERSION;
    h->status = status;
    h->total_bytes = (uint32_t)size;
    h->reserved0 = 0u;
}

static int is_session_client(const cg_server_t *s, uint64_t client_id)
{
    return s->session_active && s->session_client == client_id;
}

static void handle_hello(cg_server_t *s, const void *msg, uint64_t client_id, uint64_t arrival_ns,
                         cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_hello_request_wire_t req;
    cg_hello_ack_wire_t *ack = &reply->hello;
    uint32_t status = CG_STATUS_OK;

    memcpy(&req, (const unsigned char *)msg + offsetof(cg_hello_msg_wire_t, hello), sizeof(req));
    memset(ack, 0, sizeof(*ack));

    if (s->session_active && s->session_client != client_id) {
        status = CG_STATUS_FORBIDDEN; /* MVP: one replay client at a time */
    } else if (req.min_protocol_version > CG_PROTOCOL_VERSION || req.max_protocol_version < CG_PROTOCOL_VERSION ||
               req.min_protocol_version > req.max_protocol_version) {
        status = CG_STATUS_BAD_VERSION;
    } else if (memcmp(req.config_digest, s->config_digest, CG_DIGEST_BYTES) != 0) {
        status = CG_STATUS_CONFIG_MISMATCH; /* P0-10: never process data under different rules */
        s->config_mismatches++;
    } else if (!s->session_active) {
        s->session_active = 1;
        s->session_client = client_id;
        s->session_id = ++s->next_session_id;
        s->negotiated_version = CG_PROTOCOL_VERSION;
        s->dirty = 0;
        s->has_request = 0;
        s->last_request_id = 0;
        s->last_request_status = 0;
        cg_core_begin_session(s->core, s->session_id, arrival_ns);
    }
    reply_header(&ack->header, CG_REPLY_HELLO_ACK, status, sizeof(*ack));
    if (status == CG_STATUS_OK) ack->negotiated_version = s->negotiated_version;
    ack->max_batch = CG_MAX_BATCH;
    ack->max_wire_bytes = (uint32_t)CG_MAX_WIRE_BYTES;
    ack->capabilities = s->allow_shutdown ? CG_CAP_DEMO_SHUTDOWN : 0u;
    memcpy(ack->config_digest, s->config_digest, CG_DIGEST_BYTES);
    res->reply_len = sizeof(*ack);
}

static void handle_batch(cg_server_t *s, const void *msg, const cg_message_header_wire_t *h,
                         uint64_t client_id, uint64_t arrival_ns,
                         cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_batch_ack_wire_t *ack = &reply->batch;
    cg_frame_wire_t frames[CG_MAX_BATCH]; /* aligned local copy; msg may be unaligned */
    cg_batch_info_wire_t info;
    cg_ingest_result_t ir;

    memset(ack, 0, sizeof(*ack));
    memset(&ir, 0, sizeof(ir));
    memcpy(&info, (const unsigned char *)msg + offsetof(cg_frame_batch_wire_t, info), sizeof(info));
    res->is_batch = 1;
    res->batch_id = ++s->batch_counter;
    res->frames = h->frame_count;
    res->request_id = info.request_id;
    res->attempt = info.attempt;

    if (is_session_client(s, client_id) && s->has_request && info.request_id < s->last_request_id) {
        /* request ids only move forward within a session: a protocol violation, not a status */
        res->kind = CG_DISPATCH_ERROR;
        res->error = EINVAL;
        res->is_batch = 0;
        return;
    }
    if (!is_session_client(s, client_id)) {
        ir.status = CG_STATUS_FORBIDDEN;
        ir.queue_depth = cg_core_queue_depth(s->core);
        ir.queue_capacity = cg_core_queue_capacity(s->core);
        ir.pending_windows = cg_core_pending_windows(s->core);
        ir.pending_capacity = cg_core_pending_capacity(s->core);
    } else if (s->has_request && info.request_id == s->last_request_id && s->last_request_status != CG_STATUS_BUSY) {
        /* already committed (or refused for good): never ingest the same logical batch twice */
        ir.status = CG_STATUS_DUPLICATE;
        ir.queue_depth = cg_core_queue_depth(s->core);
        ir.queue_capacity = cg_core_queue_capacity(s->core);
        ir.pending_windows = cg_core_pending_windows(s->core);
        ir.pending_capacity = cg_core_pending_capacity(s->core);
        s->duplicate_requests++;
    } else {
        uint64_t t0;
        uint64_t t1;
        memcpy(frames, (const unsigned char *)msg + CG_BATCH_PREFIX_BYTES,
               (size_t)h->frame_count * sizeof(cg_frame_wire_t));
        t0 = s->clock_ns != NULL ? s->clock_ns(s->clock_ctx) : 0u;
        cg_core_ingest(s->core, frames, h->frame_count, arrival_ns, res->batch_id, &ir);
        t1 = s->clock_ns != NULL ? s->clock_ns(s->clock_ctx) : 0u;
        res->core_ns = t1 >= t0 ? t1 - t0 : 0u;
        if (ir.accepted > 0u) s->dirty = 1;
        s->has_request = 1;
        s->last_request_id = info.request_id;
        s->last_request_status = ir.status;
    }
    reply_header(&ack->header, CG_REPLY_BATCH_ACK, ir.status, sizeof(*ack));
    ack->accepted_frames = ir.accepted;
    ack->rejected_frames = ir.rejected;
    ack->queue_depth = ir.queue_depth;
    ack->queue_capacity = ir.queue_capacity;
    ack->core_processing_ns = res->core_ns;
    ack->server_receive_ns = arrival_ns;
    ack->request_id = info.request_id;
    ack->attempt = info.attempt;

    res->accepted = ir.accepted;
    res->rejected = ir.rejected;
    res->status = ir.status;
    res->queue_depth = ir.queue_depth;
    res->queue_capacity = ir.queue_capacity;
    res->pending_windows = ir.pending_windows;
    res->pending_capacity = ir.pending_capacity;
    res->reply_len = sizeof(*ack);
}

static void handle_stats(cg_server_t *s, cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_stats_reply_wire_t *st = &reply->stats;
    const cg_core_stats_t *cs = &s->core->stats;
    memset(st, 0, sizeof(*st));
    reply_header(&st->header, CG_REPLY_STATS, CG_STATUS_OK, sizeof(*st));
    st->batches_received = cs->batches;
    st->frames_received = cs->frames_received;
    st->frames_rejected = cs->frames_rejected;
    st->anomalies_total = cs->anomalies_total;
    st->queue_depth = cg_core_queue_depth(s->core);
    st->queue_capacity = cg_core_queue_capacity(s->core);
    st->state_flags = (s->session_active ? CG_STATE_SESSION_ACTIVE : 0u) |
                      (s->allow_shutdown ? CG_STATE_SHUTDOWN_ALLOWED : 0u);
    st->pending_windows = cg_core_pending_windows(s->core);
    res->reply_len = sizeof(*st);
}

static void handle_flush(cg_server_t *s, uint64_t client_id, uint64_t now_ns,
                         cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_flush_ack_wire_t *ack = &reply->flush;
    memset(ack, 0, sizeof(*ack));
    if (!is_session_client(s, client_id)) {
        reply_header(&ack->header, CG_REPLY_FLUSH_ACK, CG_STATUS_FORBIDDEN, sizeof(*ack));
    } else {
        cg_flush_result_t fr;
        cg_core_flush(s->core, now_ns, &fr);
        s->dirty = 0;
        reply_header(&ack->header, CG_REPLY_FLUSH_ACK, CG_STATUS_OK, sizeof(*ack));
        ack->windows_closed = fr.windows_closed;
        ack->windows_timed_out = fr.windows_timed_out;
        ack->events_emitted = fr.events_emitted;
        ack->flush_flags = CG_FLUSH_CORE_DONE;
        res->flush_barrier = 1; /* LOGS_DRAINED is added by cg_server_finish_flush() */
    }
    res->reply_len = sizeof(*ack);
}

static void handle_shutdown(cg_server_t *s, uint64_t client_id, cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_shutdown_ack_wire_t *ack = &reply->shutdown;
    memset(ack, 0, sizeof(*ack));
    /* test builds only, and only the client that owns the session may stop the monitor */
    if (s->allow_shutdown && is_session_client(s, client_id)) {
        reply_header(&ack->header, CG_REPLY_SHUTDOWN_ACK, CG_STATUS_OK, sizeof(*ack));
        ack->server_state = CG_SERVER_STOPPING;
        res->stop = 1; /* stop even if the client vanishes before MsgReply */
    } else {
        reply_header(&ack->header, CG_REPLY_SHUTDOWN_ACK, CG_STATUS_FORBIDDEN, sizeof(*ack));
        ack->server_state = CG_SERVER_RUNNING;
    }
    res->reply_len = sizeof(*ack);
}

void cg_server_dispatch(cg_server_t *s, const void *msg, size_t len, uint64_t client_id,
                        uint64_t arrival_ns, cg_reply_buffer_t *reply, cg_dispatch_result_t *res)
{
    cg_message_header_wire_t h;
    int err;

    memset(res, 0, sizeof(*res));
    memset(&h, 0, sizeof(h));
    if (msg != NULL && len >= sizeof(uint16_t)) memcpy(&res->request_type, msg, sizeof(uint16_t));
    err = cg_validate_request(msg, len, &h);
    if (err != 0) {
        res->kind = CG_DISPATCH_ERROR;
        res->error = err;
        return;
    }
    res->kind = CG_DISPATCH_REPLY;
    switch (h.message_type) {
    case CG_MSG_HELLO:       handle_hello(s, msg, client_id, arrival_ns, reply, res); break;
    case CG_MSG_FRAME_BATCH: handle_batch(s, msg, &h, client_id, arrival_ns, reply, res); break;
    case CG_MSG_GET_STATS:   handle_stats(s, reply, res); break;
    case CG_MSG_FLUSH:       handle_flush(s, client_id, arrival_ns, reply, res); break;
    case CG_MSG_SHUTDOWN:    handle_shutdown(s, client_id, reply, res); break;
    default:
        res->kind = CG_DISPATCH_ERROR;
        res->error = ENOSYS;
        break;
    }
}

void cg_server_finish_flush(cg_reply_buffer_t *reply, int logs_ok)
{
    if (reply->header.message_type != CG_REPLY_FLUSH_ACK || reply->header.status != CG_STATUS_OK) return;
    if (logs_ok) reply->flush.flush_flags |= CG_FLUSH_LOGS_DRAINED;
    else reply->header.status = CG_STATUS_INTERNAL;
}

void cg_server_tick(cg_server_t *s, uint64_t now_ns)
{
    if (s->session_active) cg_core_tick(s->core, now_ns);
}

void cg_server_client_disconnected(cg_server_t *s, uint64_t client_id, uint64_t now_ns)
{
    if (!is_session_client(s, client_id)) return;
    cg_core_end_session(s->core, now_ns, s->dirty);
    s->session_active = 0;
    s->session_client = 0;
    s->dirty = 0;
}

void cg_build_request_header(cg_message_header_wire_t *h, uint16_t type, uint32_t total_bytes,
                             uint32_t frame_count, uint32_t frame_bytes)
{
    memset(h, 0, sizeof(*h));
    h->message_type = type;
    h->schema_version = (uint16_t)CG_SCHEMA_VERSION;
    h->magic = CG_WIRE_MAGIC;
    h->total_bytes = total_bytes;
    h->frame_count = frame_count;
    h->frame_bytes = frame_bytes;
    h->flags = 0u;
}

int cg_validate_reply(const void *buf, size_t received_len, uint16_t expected_type, size_t expected_size)
{
    cg_reply_header_wire_t h;
    if (buf == NULL || received_len != expected_size || expected_size < sizeof(h)) return -1;
    memcpy(&h, buf, sizeof(h));
    if (h.message_type != expected_type) return -1;
    if (h.schema_version != CG_SCHEMA_VERSION) return -1;
    if (h.total_bytes != expected_size) return -1;
    if (h.reserved0 != 0u) return -1;
    return 0;
}
