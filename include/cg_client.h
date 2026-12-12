/* Client-side reply checks (audit P0-05). Every reply is checked for length, header, status and
 * internal consistency before the client uses any field. Portable, unit-tested on the host. */
#ifndef CG_CLIENT_H
#define CG_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "cg_protocol.h"

typedef enum {
    CG_ACK_OK = 0,      /* well-formed, request done */
    CG_ACK_BUSY,        /* BATCH_ACK only: nothing accepted, the same batch may be resent */
    CG_ACK_REFUSED,     /* well-formed refusal (BAD_VERSION, FORBIDDEN, INTERNAL) */
    CG_ACK_INVALID      /* malformed or inconsistent: transport/protocol violation */
} cg_ack_kind_t;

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
