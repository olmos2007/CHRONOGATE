/* Shared-memory request ring: see include/cg_ring.h for the protocol and the trust rules. */
#include "cg_ring.h"

#include <errno.h>
#include <string.h>

#include "cg_dispatch.h"

#if !defined(__GNUC__) && !defined(__clang__)
#error "cg_ring.c needs the GCC/Clang __atomic builtins"
#endif
#if !defined(__GCC_ATOMIC_LLONG_LOCK_FREE) || __GCC_ATOMIC_LLONG_LOCK_FREE != 2
#error "64-bit atomics must be lock-free to be shared between processes"
#endif

_Static_assert((CG_RING_SLOTS & (CG_RING_SLOTS - 1u)) == 0u, "CG_RING_SLOTS must be a power of two");
_Static_assert(CG_RING_REQ_CAP >= CG_MAX_WIRE_BYTES, "a ring slot must hold the largest request");
_Static_assert(CG_RING_REP_CAP >= sizeof(cg_reply_buffer_t), "a ring slot must hold the largest reply");
_Static_assert(CG_RING_REQ_CAP % 8u == 0u && CG_RING_REP_CAP % 8u == 0u, "slot areas keep 8-byte alignment");
_Static_assert(offsetof(cg_ring_t, posted) % 64u == 0u, "posted has its own cache line");
_Static_assert(offsetof(cg_ring_t, completed) % 64u == 0u, "completed has its own cache line");
_Static_assert(offsetof(cg_ring_t, slot) % 64u == 0u, "slots start on a cache line");

static uint64_t load_acquire(const uint64_t *v)
{
    return __atomic_load_n(v, __ATOMIC_ACQUIRE);
}

static void store_release(uint64_t *v, uint64_t x)
{
    __atomic_store_n(v, x, __ATOMIC_RELEASE);
}

/* Plain fields of a slot written by the peer: read them through a volatile access, once. */
static uint64_t peek_u64(const uint64_t *v)
{
    return *(const volatile uint64_t *)v;
}

static uint32_t peek_u32(const uint32_t *v)
{
    return *(const volatile uint32_t *)v;
}

static int32_t peek_i32(const int32_t *v)
{
    return *(const volatile int32_t *)v;
}

void cg_ring_init(cg_ring_t *r)
{
    memset(r, 0, sizeof(*r));
    r->magic = CG_RING_MAGIC;
    r->version = CG_RING_VERSION;
    r->slots = CG_RING_SLOTS;
    r->slot_bytes = (uint32_t)sizeof(cg_ring_slot_t);
    r->total_bytes = (uint64_t)sizeof(cg_ring_t);
    store_release(&r->posted, 0u);
    store_release(&r->completed, 0u);
}

int cg_ring_check_header(const cg_ring_t *r, size_t mapped_bytes)
{
    if (mapped_bytes < sizeof(cg_ring_t)) return EPROTO;
    if (peek_u32(&r->magic) != CG_RING_MAGIC || peek_u32(&r->version) != CG_RING_VERSION) return EPROTO;
    if (peek_u32(&r->slots) != CG_RING_SLOTS || peek_u32(&r->slot_bytes) != (uint32_t)sizeof(cg_ring_slot_t))
        return EPROTO;
    if (peek_u64(&r->total_bytes) != (uint64_t)sizeof(cg_ring_t)) return EPROTO;
    return 0;
}

void cg_ring_producer_init(cg_ring_producer_t *p)
{
    p->next = 0u;
    p->acked = 0u;
}

void cg_ring_consumer_init(cg_ring_consumer_t *c)
{
    c->next = 0u;
    c->taken = 0u;
}

int cg_ring_post(cg_ring_t *r, cg_ring_producer_t *p, const void *req, size_t len, uint64_t *ticket)
{
    cg_ring_slot_t *s;
    if (len == 0u || len > CG_RING_REQ_CAP) return EMSGSIZE;
    if (p->next - p->acked >= CG_RING_SLOTS) return EAGAIN;
    s = &r->slot[p->next & (CG_RING_SLOTS - 1u)];
    memcpy(s->req, req, len);
    s->req_len = (uint32_t)len;
    s->ticket = p->next;
    *ticket = p->next;
    p->next++;
    store_release(&r->posted, p->next); /* publishes the slot */
    return 0;
}

int cg_ring_poll_reply(cg_ring_t *r, cg_ring_producer_t *p, uint64_t ticket, void *rep, size_t cap,
                       size_t *rep_len, int *rep_error)
{
    const cg_ring_slot_t *s;
    uint64_t done;
    uint32_t len;
    int32_t err;
    if (ticket != p->acked || ticket >= p->next) return EINVAL;
    done = load_acquire(&r->completed);
    if (done > p->next) return EPROTO;   /* replies to requests never posted */
    if (done <= ticket) return EAGAIN;
    s = &r->slot[ticket & (CG_RING_SLOTS - 1u)];
    if (peek_u64(&s->rep_ticket) != ticket) return EPROTO;
    len = peek_u32(&s->rep_len);
    err = peek_i32(&s->rep_error);
    if (len > CG_RING_REP_CAP || err < 0 || (err != 0 && len != 0u) || (err == 0 && len == 0u)) return EPROTO;
    if (len > cap) return EMSGSIZE;
    if (len > 0u) memcpy(rep, s->rep, len);
    *rep_len = len;
    *rep_error = err;
    p->acked++;
    return 0;
}

int cg_ring_take(cg_ring_t *r, cg_ring_consumer_t *c, void *buf, size_t cap, size_t *len, uint64_t *ticket)
{
    const cg_ring_slot_t *s;
    uint64_t posted;
    uint32_t n;
    if (c->taken) return EBUSY;
    posted = load_acquire(&r->posted);
    if (posted == c->next) return EAGAIN;
    /* the producer can neither take back a request nor run more than a ring ahead */
    if (posted < c->next || posted - c->next > CG_RING_SLOTS) return EPROTO;
    s = &r->slot[c->next & (CG_RING_SLOTS - 1u)];
    if (peek_u64(&s->ticket) != c->next) return EPROTO;
    n = peek_u32(&s->req_len);              /* read once: the copy below uses this snapshot */
    if (n == 0u || n > CG_RING_REQ_CAP) return EPROTO;
    if (n > cap) return EMSGSIZE;
    memcpy(buf, s->req, n);
    *len = n;
    *ticket = c->next;
    c->taken = 1u;
    return 0;
}

int cg_ring_complete(cg_ring_t *r, cg_ring_consumer_t *c, uint64_t ticket, const void *rep, size_t len, int error)
{
    cg_ring_slot_t *s;
    if (!c->taken || ticket != c->next) return EINVAL;
    if (len > CG_RING_REP_CAP) return EMSGSIZE;
    if (error < 0 || (error != 0 && len != 0u) || (error == 0 && len == 0u)) return EINVAL;
    s = &r->slot[ticket & (CG_RING_SLOTS - 1u)];
    if (len > 0u) memcpy(s->rep, rep, len);
    s->rep_len = (uint32_t)len;
    s->rep_error = (int32_t)error;
    s->rep_ticket = ticket;
    c->next++;
    c->taken = 0u;
    store_release(&r->completed, c->next); /* publishes the reply */
    return 0;
}
