/* Shared-memory request ring for the optional QNX transport "ring" (docs/shm_ring.md).
 *
 * One producer (the client) and one consumer (the monitor) share a cg_ring_t. The producer copies a
 * request into a slot and publishes it by advancing `posted`; the consumer copies it out, serves it
 * and publishes the reply in the same slot by advancing `completed`. Notification (a pulse each way
 * on QNX) is the transport's business: this module only moves bytes and checks the other side.
 *
 * Trust: the shared memory is writable by both processes, so neither side trusts what the other
 * wrote. Each side keeps its own cursor in private memory (cg_ring_producer_t, cg_ring_consumer_t)
 * and never reads its position back from the shared block. The consumer copies the request into a
 * private buffer before anything looks at it (no check-then-use on shared bytes), and every count
 * read from the shared block is checked against the private cursor: a value that no correct peer
 * could have written is EPROTO, and the caller stops using the ring.
 *
 * Portable C11 with GCC/Clang __atomic builtins (release on publish, acquire on observe); 64-bit
 * atomics must be lock-free so that they work between processes (checked at compile time).
 */
#ifndef CG_RING_H
#define CG_RING_H

#include <stddef.h>
#include <stdint.h>

#include "cg_protocol.h"

#define CG_RING_MAGIC   0x43475247u /* "CGRG" */
#define CG_RING_VERSION 1u
#define CG_RING_SLOTS   8u          /* power of two */
#define CG_RING_REQ_CAP 1600u       /* >= CG_MAX_WIRE_BYTES, multiple of 8 */
#define CG_RING_REP_CAP 128u        /* >= every reply of cg_protocol.h */

typedef struct {
    uint64_t ticket;     /* producer: ticket of the request in this slot */
    uint32_t req_len;    /* producer: bytes of req */
    uint32_t reserved0;
    uint64_t rep_ticket; /* consumer: ticket the reply answers */
    uint32_t rep_len;    /* consumer: bytes of rep */
    int32_t  rep_error;  /* consumer: 0, or an errno value (the request was refused, like MsgError) */
    uint8_t  req[CG_RING_REQ_CAP];
    uint8_t  rep[CG_RING_REP_CAP];
} cg_ring_slot_t;

typedef struct {
    /* written once by the creator before the peer maps the block */
    uint32_t magic;
    uint32_t version;
    uint32_t slots;
    uint32_t slot_bytes;
    uint64_t total_bytes;
    uint8_t  pad0[40];
    uint64_t posted;     /* producer: tickets 0 .. posted-1 are published (own cache line) */
    uint8_t  pad1[56];
    uint64_t completed;  /* consumer: tickets 0 .. completed-1 have their reply (own cache line) */
    uint8_t  pad2[56];
    cg_ring_slot_t slot[CG_RING_SLOTS];
} cg_ring_t;

typedef struct {
    uint64_t next;  /* ticket of the next request to post */
    uint64_t acked; /* tickets below this have had their reply read */
} cg_ring_producer_t;

typedef struct {
    uint64_t next;  /* ticket of the next request to serve */
    uint64_t taken; /* 1 while a request was taken and not completed yet */
} cg_ring_consumer_t;

/* Creator: fills the header and zeroes the rest. */
void cg_ring_init(cg_ring_t *r);
/* Peer: 0 if the mapped block (mapped_bytes long) has the header this build expects, else EPROTO. */
int cg_ring_check_header(const cg_ring_t *r, size_t mapped_bytes);

void cg_ring_producer_init(cg_ring_producer_t *p);
void cg_ring_consumer_init(cg_ring_consumer_t *c);

/* Producer: copies `len` bytes into the next slot and publishes them. 0 and *ticket, EMSGSIZE (len 0
 * or above CG_RING_REQ_CAP), EAGAIN (every slot holds a request whose reply was not read yet). */
int cg_ring_post(cg_ring_t *r, cg_ring_producer_t *p, const void *req, size_t len, uint64_t *ticket);
/* Producer: the reply to the oldest unread ticket. 0 with the reply copied (rep_len bytes, *rep_error
 * set), EAGAIN (not served yet), EINVAL (ticket is not the oldest unread one), EMSGSIZE (reply larger
 * than cap) or EPROTO (the consumer wrote counts or a slot no correct consumer writes). */
int cg_ring_poll_reply(cg_ring_t *r, cg_ring_producer_t *p, uint64_t ticket, void *rep, size_t cap,
                       size_t *rep_len, int *rep_error);

/* Consumer: copies the next request into buf (private memory). 0 with *len and *ticket, EAGAIN
 * (nothing posted), EBUSY (the last request taken is not completed yet) or EPROTO (the producer
 * published a count, length or ticket no correct producer writes). */
int cg_ring_take(cg_ring_t *r, cg_ring_consumer_t *c, void *buf, size_t cap, size_t *len, uint64_t *ticket);
/* Consumer: publishes the reply (len > 0 bytes with error 0, or len 0 with an errno value) of the
 * request taken last. 0, EINVAL (no request taken, another ticket, or a bad len/error pair) or
 * EMSGSIZE (len above CG_RING_REP_CAP). */
int cg_ring_complete(cg_ring_t *r, cg_ring_consumer_t *c, uint64_t ticket, const void *rep, size_t len, int error);

#endif /* CG_RING_H */
