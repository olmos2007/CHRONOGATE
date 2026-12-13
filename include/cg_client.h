/* Client-side reply checks (audit P0-05). Every reply is checked for length, header, status and
 * internal consistency before the client uses any field. Portable, unit-tested on the host. */
#ifndef CG_CLIENT_H
#define CG_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "cg_protocol.h"
#include "cg_budget.h"

typedef enum {
    CG_ACK_OK = 0,      /* well-formed, request done */
    CG_ACK_BUSY,        /* BATCH_ACK only: nothing accepted, the same batch may be resent */
    CG_ACK_REFUSED,     /* well-formed refusal (BAD_VERSION, FORBIDDEN, INTERNAL) */
    CG_ACK_INVALID      /* malformed or inconsistent: transport/protocol violation */
} cg_ack_kind_t;

typedef enum {
    CG_SEND_DONE, CG_SEND_RETRY, CG_SEND_EXHAUSTED,
    CG_SEND_UNKNOWN_OUTCOME, CG_SEND_PROTOCOL_ERROR, CG_SEND_CLOCK_ERROR
} cg_send_step_t;

/* Purely portable transition after a batch attempt. Only an explicit BUSY
 * permits resending. A confirmed OK is accounted even if the clock failed;
 * the caller still stops on its clock error. No time or transport calls here. */
static inline cg_send_step_t cg_after_attempt(cg_budget_t *budget, int replied,
        cg_ack_kind_t ack, int clock_ok, uint64_t now, uint32_t attempt,
        uint32_t retries, cg_limit_t limit, uint64_t sleep_ns, uint64_t *pause_ns)
{
    *pause_ns = 0;
    if (!replied) return CG_SEND_UNKNOWN_OUTCOME;
    if (ack == CG_ACK_OK) return CG_SEND_DONE;
    if (!clock_ok) return CG_SEND_CLOCK_ERROR;
    if (ack != CG_ACK_BUSY || attempt == 0u) return CG_SEND_PROTOCOL_ERROR;
    if (attempt == UINT32_MAX) return CG_SEND_EXHAUSTED;
    cg_budget_on_busy(budget, attempt, now, limit);
    return cg_budget_retry(budget, now, attempt, retries, sleep_ns, pause_ns)
        == CG_BUDGET_OK ? CG_SEND_RETRY : CG_SEND_EXHAUSTED;
}

/* received_len is the MsgSend() return value (reply length contract, protocol 2).
 * why (optional) receives a short reason for anything other than CG_ACK_OK/CG_ACK_BUSY.
 * Protocol 3: HELLO_ACK must carry the client's own config digest (P0-10); BATCH_ACK must echo the
 * request_id and attempt that were sent (P1-04). */
cg_ack_kind_t cg_check_hello_ack(const cg_hello_ack_wire_t *a, size_t received_len,
                                 const uint8_t my_digest[CG_DIGEST_BYTES], char *why, size_t n);
cg_ack_kind_t cg_check_batch_ack(const cg_batch_ack_wire_t *a, size_t received_len, uint32_t frames_sent,
                                 uint64_t request_id, uint32_t attempt, char *why, size_t n);
cg_ack_kind_t cg_check_stats_reply(const cg_stats_reply_wire_t *a, size_t received_len, char *why, size_t n);
cg_ack_kind_t cg_check_flush_ack(const cg_flush_ack_wire_t *a, size_t received_len, char *why, size_t n);
cg_ack_kind_t cg_check_shutdown_ack(const cg_shutdown_ack_wire_t *a, size_t received_len, char *why, size_t n);

#endif /* CG_CLIENT_H */
