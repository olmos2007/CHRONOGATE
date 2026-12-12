#include "cg_client.h"

#include <stdio.h>
#include <string.h>

#include "cg_dispatch.h"

static cg_ack_kind_t bad(char *why, size_t n, const char *msg)
{
    if (why != NULL && n > 0u) (void)snprintf(why, n, "%s", msg);
    return CG_ACK_INVALID;
}

static cg_ack_kind_t refused(char *why, size_t n, const char *msg)
{
    if (why != NULL && n > 0u) (void)snprintf(why, n, "%s", msg);
    return CG_ACK_REFUSED;
}

cg_ack_kind_t cg_check_hello_ack(const cg_hello_ack_wire_t *a, size_t received_len,
                                 const uint8_t my_digest[CG_DIGEST_BYTES], char *why, size_t n)
{
    if (cg_validate_reply(a, received_len, CG_REPLY_HELLO_ACK, sizeof(*a)) != 0) return bad(why, n, "HELLO_ACK length/header");
    if (a->header.status == CG_STATUS_BAD_VERSION) return refused(why, n, "HELLO refused: protocol version");
    if (a->header.status == CG_STATUS_FORBIDDEN) return refused(why, n, "HELLO refused: another session is active");
    if (a->header.status == CG_STATUS_CONFIG_MISMATCH) {
        return refused(why, n, "HELLO refused: the monitor runs a different configuration (config digest)");
    }
    if (a->header.status != CG_STATUS_OK) return bad(why, n, "HELLO_ACK unknown status");
    if (memcmp(a->config_digest, my_digest, CG_DIGEST_BYTES) != 0) {
        return bad(why, n, "HELLO_ACK OK but the server's config digest differs");
    }
    if (a->negotiated_version != CG_PROTOCOL_VERSION) return bad(why, n, "HELLO_ACK negotiated an unsupported version");
    if (a->max_batch == 0u || a->max_batch > CG_MAX_BATCH) return bad(why, n, "HELLO_ACK max_batch out of range");
    if (a->max_wire_bytes != (uint32_t)CG_MAX_WIRE_BYTES) return bad(why, n, "HELLO_ACK max_wire_bytes mismatch");
    if ((a->capabilities & ~CG_CAP_KNOWN) != 0u) return bad(why, n, "HELLO_ACK unknown capability bits");
    return CG_ACK_OK;
}

cg_ack_kind_t cg_check_batch_ack(const cg_batch_ack_wire_t *a, size_t received_len, uint32_t frames_sent,
                                 uint64_t request_id, uint32_t attempt, char *why, size_t n)
{
    if (cg_validate_reply(a, received_len, CG_REPLY_BATCH_ACK, sizeof(*a)) != 0) return bad(why, n, "BATCH_ACK length/header");
    if (a->request_id != request_id || a->attempt != attempt || a->reserved1 != 0u) {
        return bad(why, n, "BATCH_ACK is not the answer to this request (request_id/attempt)");
    }
    if (a->queue_depth > a->queue_capacity) return bad(why, n, "BATCH_ACK queue_depth > queue_capacity");
    switch (a->header.status) {
    case CG_STATUS_OK:
        /* both are <= CG_MAX_BATCH on a valid ACK, so the sum cannot overflow */
        if (a->accepted_frames > CG_MAX_BATCH || a->rejected_frames > CG_MAX_BATCH ||
            a->accepted_frames + a->rejected_frames != frames_sent) {
            return bad(why, n, "BATCH_ACK accepted + rejected != frames sent");
        }
        return CG_ACK_OK;
    case CG_STATUS_BUSY:
        if (a->accepted_frames != 0u || a->rejected_frames != 0u) return bad(why, n, "BUSY with a partial commit");
        return CG_ACK_BUSY;
    case CG_STATUS_FORBIDDEN:
        if (a->accepted_frames != 0u || a->rejected_frames != 0u) return bad(why, n, "FORBIDDEN with frame counts");
        return refused(why, n, "batch refused: no session");
    case CG_STATUS_DUPLICATE:
        if (a->accepted_frames != 0u || a->rejected_frames != 0u) return bad(why, n, "DUPLICATE with frame counts");
        return refused(why, n, "batch refused: request_id already committed");
    default:
        return bad(why, n, "BATCH_ACK unknown status");
    }
}

cg_ack_kind_t cg_check_stats_reply(const cg_stats_reply_wire_t *a, size_t received_len, char *why, size_t n)
{
    if (cg_validate_reply(a, received_len, CG_REPLY_STATS, sizeof(*a)) != 0) return bad(why, n, "STATS_REPLY length/header");
    if (a->header.status != CG_STATUS_OK) return bad(why, n, "STATS_REPLY status");
    if (a->queue_depth > a->queue_capacity) return bad(why, n, "STATS_REPLY queue_depth > queue_capacity");
    if (a->frames_rejected > a->frames_received) return bad(why, n, "STATS_REPLY rejected > received");
    if ((a->state_flags & ~CG_STATE_KNOWN) != 0u) return bad(why, n, "STATS_REPLY unknown state bits");
    return CG_ACK_OK;
}

cg_ack_kind_t cg_check_flush_ack(const cg_flush_ack_wire_t *a, size_t received_len, char *why, size_t n)
{
    if (cg_validate_reply(a, received_len, CG_REPLY_FLUSH_ACK, sizeof(*a)) != 0) return bad(why, n, "FLUSH_ACK length/header");
    if ((a->flush_flags & ~CG_FLUSH_KNOWN) != 0u) return bad(why, n, "FLUSH_ACK unknown flag bits");
    if (a->header.status == CG_STATUS_FORBIDDEN) return refused(why, n, "FLUSH refused: not the session owner");
    if (a->header.status == CG_STATUS_INTERNAL) return refused(why, n, "FLUSH failed on the server (log I/O)");
    if (a->header.status != CG_STATUS_OK) return bad(why, n, "FLUSH_ACK unknown status");
    if ((a->flush_flags & CG_FLUSH_CORE_DONE) == 0u) return bad(why, n, "FLUSH_ACK OK without CORE_DONE");
    if (a->windows_timed_out > a->windows_closed) return bad(why, n, "FLUSH_ACK timed_out > closed");
    return CG_ACK_OK;
}

cg_ack_kind_t cg_check_shutdown_ack(const cg_shutdown_ack_wire_t *a, size_t received_len, char *why, size_t n)
{
    if (cg_validate_reply(a, received_len, CG_REPLY_SHUTDOWN_ACK, sizeof(*a)) != 0) return bad(why, n, "SHUTDOWN_ACK length/header");
    if (a->reserved0 != 0u) return bad(why, n, "SHUTDOWN_ACK reserved field");
    if (a->header.status == CG_STATUS_OK && a->server_state == CG_SERVER_STOPPING) return CG_ACK_OK;
    if (a->header.status == CG_STATUS_FORBIDDEN && a->server_state == CG_SERVER_RUNNING) {
        return refused(why, n, "SHUTDOWN refused (disabled, or not the session owner)");
    }
    return bad(why, n, "SHUTDOWN_ACK inconsistent status/state");
}
