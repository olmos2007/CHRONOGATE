/* Shared-memory request ring (include/cg_ring.h): protocol, limits, a hostile peer on either side,
 * and a two-thread stress run (producer and consumer on separate threads, pipelined up to the ring
 * size). Runs on the host (CI, sanitizers) and on the QNX target. */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

#include "cg_ring.h"
#include "cg_test.h"

static cg_ring_t g_ring; /* ~14 KiB: static, as the transport maps it */

static void fill(uint8_t *b, size_t n, uint64_t seed)
{
    for (size_t i = 0; i < n; ++i) b[i] = (uint8_t)((seed * 131u + i * 7u) & 0xffu);
}

static int same(const uint8_t *b, size_t n, uint64_t seed)
{
    for (size_t i = 0; i < n; ++i)
        if (b[i] != (uint8_t)((seed * 131u + i * 7u) & 0xffu)) return 0;
    return 1;
}

static void test_header(void)
{
    cg_ring_t *r = &g_ring;
    cg_ring_init(r);
    CHECK(cg_ring_check_header(r, sizeof(*r)) == 0);
    CHECK(cg_ring_check_header(r, sizeof(*r) - 1u) == EPROTO);
    r->magic ^= 1u;
    CHECK(cg_ring_check_header(r, sizeof(*r)) == EPROTO);
    cg_ring_init(r);
    r->version = 2u;
    CHECK(cg_ring_check_header(r, sizeof(*r)) == EPROTO);
    cg_ring_init(r);
    r->slots = 16u;
    CHECK(cg_ring_check_header(r, sizeof(*r)) == EPROTO);
    cg_ring_init(r);
    r->slot_bytes = 64u;
    CHECK(cg_ring_check_header(r, sizeof(*r)) == EPROTO);
    cg_ring_init(r);
    r->total_bytes = 1u;
    CHECK(cg_ring_check_header(r, sizeof(*r)) == EPROTO);
}

static void test_round_trip(void)
{
    cg_ring_t *r = &g_ring;
    cg_ring_producer_t p;
    cg_ring_consumer_t c;
    uint8_t req[CG_RING_REQ_CAP], buf[CG_RING_REQ_CAP], rep[CG_RING_REP_CAP];
    uint64_t t = 99, tc = 99;
    size_t len = 0, rl = 0;
    int err = -1;
    cg_ring_init(r);
    cg_ring_producer_init(&p);
    cg_ring_consumer_init(&c);

    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EAGAIN);
    fill(req, 40, 1);
    CHECK(cg_ring_post(r, &p, req, 40, &t) == 0);
    CHECK_EQ_U64(t, 0);
    CHECK(cg_ring_poll_reply(r, &p, 0, rep, sizeof(rep), &rl, &err) == EAGAIN);
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0);
    CHECK_EQ_U64(len, 40);
    CHECK_EQ_U64(tc, 0);
    CHECK(same(buf, len, 1));
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EBUSY); /* one request at a time */
    fill(rep, 64, 2);
    CHECK(cg_ring_complete(r, &c, 1, rep, 64, 0) == EINVAL);          /* not the ticket taken */
    CHECK(cg_ring_complete(r, &c, 0, rep, 64, 0) == 0);
    CHECK(cg_ring_complete(r, &c, 0, rep, 64, 0) == EINVAL);          /* nothing taken now */
    memset(rep, 0, sizeof(rep));
    CHECK(cg_ring_poll_reply(r, &p, 1, rep, sizeof(rep), &rl, &err) == EINVAL);
    CHECK(cg_ring_poll_reply(r, &p, 0, rep, sizeof(rep), &rl, &err) == 0);
    CHECK_EQ_U64(rl, 64);
    CHECK(err == 0);
    CHECK(same(rep, 64, 2));
    CHECK(cg_ring_poll_reply(r, &p, 0, rep, sizeof(rep), &rl, &err) == EINVAL); /* read once */

    /* a refused request: no reply bytes, an errno value */
    CHECK(cg_ring_post(r, &p, req, 24, &t) == 0);
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0);
    CHECK(cg_ring_complete(r, &c, tc, NULL, 0, -5) == EINVAL);
    CHECK(cg_ring_complete(r, &c, tc, rep, 16, EINVAL) == EINVAL);
    CHECK(cg_ring_complete(r, &c, tc, NULL, 0, 0) == EINVAL);
    CHECK(cg_ring_complete(r, &c, tc, rep, CG_RING_REP_CAP + 1u, 0) == EMSGSIZE);
    CHECK(cg_ring_complete(r, &c, tc, NULL, 0, EINVAL) == 0);
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == 0);
    CHECK_EQ_U64(rl, 0);
    CHECK(err == EINVAL);
}

static void test_limits_and_wrap(void)
{
    cg_ring_t *r = &g_ring;
    cg_ring_producer_t p;
    cg_ring_consumer_t c;
    uint8_t req[CG_RING_REQ_CAP + 8u], buf[CG_RING_REQ_CAP], rep[CG_RING_REP_CAP];
    uint64_t t = 0, tc = 0;
    size_t len = 0, rl = 0;
    int err = 0;
    cg_ring_init(r);
    cg_ring_producer_init(&p);
    cg_ring_consumer_init(&c);

    CHECK(cg_ring_post(r, &p, req, 0, &t) == EMSGSIZE);
    CHECK(cg_ring_post(r, &p, req, CG_RING_REQ_CAP + 1u, &t) == EMSGSIZE);
    fill(req, CG_RING_REQ_CAP, 3);
    CHECK(cg_ring_post(r, &p, req, CG_RING_REQ_CAP, &t) == 0);
    CHECK(cg_ring_take(r, &c, buf, 100, &len, &tc) == EMSGSIZE);      /* caller's buffer too small */
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0);
    CHECK(same(buf, CG_RING_REQ_CAP, 3));
    fill(rep, CG_RING_REP_CAP, 4);
    CHECK(cg_ring_complete(r, &c, tc, rep, CG_RING_REP_CAP, 0) == 0);
    CHECK(cg_ring_poll_reply(r, &p, t, rep, 10, &rl, &err) == EMSGSIZE); /* producer's buffer too small */
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == 0);

    /* full: every slot holds a request whose reply was not read */
    for (unsigned i = 0; i < CG_RING_SLOTS; ++i) CHECK(cg_ring_post(r, &p, req, 8, &t) == 0);
    CHECK(cg_ring_post(r, &p, req, 8, &t) == EAGAIN);
    /* serving does not free a slot: the reply in it must be read first */
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0);
    CHECK(cg_ring_complete(r, &c, tc, rep, 16, 0) == 0);
    CHECK(cg_ring_post(r, &p, req, 8, &t) == EAGAIN);
    CHECK(cg_ring_poll_reply(r, &p, tc, rep, sizeof(rep), &rl, &err) == 0);
    CHECK(cg_ring_post(r, &p, req, 8, &t) == 0);
    while (cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0) {
        CHECK(cg_ring_complete(r, &c, tc, rep, 16, 0) == 0);
        CHECK(cg_ring_poll_reply(r, &p, tc, rep, sizeof(rep), &rl, &err) == 0);
    }
    CHECK_EQ_U64(p.next, c.next);

    /* many laps: every ticket lands in the right slot with its own bytes */
    for (uint64_t i = 0; i < 1000u; ++i) {
        const size_t n = 1u + (size_t)((i * 37u) % CG_RING_REQ_CAP);
        uint64_t got = 0;
        fill(req, n, i);
        CHECK(cg_ring_post(r, &p, req, n, &t) == 0);
        CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &got) == 0);
        CHECK(got == t && len == n && same(buf, n, i));
        fill(rep, 1u + (size_t)(i % CG_RING_REP_CAP), i + 1u);
        CHECK(cg_ring_complete(r, &c, got, rep, 1u + (size_t)(i % CG_RING_REP_CAP), 0) == 0);
        memset(rep, 0, sizeof(rep));
        CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == 0);
        CHECK(rl == 1u + (size_t)(i % CG_RING_REP_CAP) && same(rep, rl, i + 1u));
    }
}

/* The consumer never trusts the counts or slots the producer wrote. */
static void test_hostile_producer(void)
{
    cg_ring_t *r = &g_ring;
    cg_ring_producer_t p;
    cg_ring_consumer_t c;
    uint8_t req[64] = {0}, buf[CG_RING_REQ_CAP];
    uint64_t t = 0, tc = 0;
    size_t len = 0;

    cg_ring_init(r);
    cg_ring_producer_init(&p);
    cg_ring_consumer_init(&c);
    r->posted = CG_RING_SLOTS + 1u;                         /* more than a ring ahead */
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EPROTO);

    cg_ring_init(r);
    cg_ring_consumer_init(&c);
    c.next = 5u;
    r->posted = 3u;                                          /* taken back */
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EPROTO);

    cg_ring_init(r);
    cg_ring_producer_init(&p);
    cg_ring_consumer_init(&c);
    CHECK(cg_ring_post(r, &p, req, sizeof(req), &t) == 0);
    r->slot[0].ticket = 7u;                                  /* slot of another lap */
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EPROTO);
    r->slot[0].ticket = 0u;
    r->slot[0].req_len = 0u;
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EPROTO);
    r->slot[0].req_len = CG_RING_REQ_CAP + 1u;
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == EPROTO);
    r->slot[0].req_len = sizeof(req);
    CHECK(cg_ring_take(r, &c, buf, sizeof(buf), &len, &tc) == 0);
    /* what the producer writes after the take does not reach the private copy */
    memset(r->slot[0].req, 0xee, sizeof(req));
    CHECK(buf[0] == 0u && buf[sizeof(req) - 1u] == 0u);
}

/* The producer never trusts the counts or slots the consumer wrote. */
static void test_hostile_consumer(void)
{
    cg_ring_t *r = &g_ring;
    cg_ring_producer_t p;
    uint8_t req[16] = {0}, rep[CG_RING_REP_CAP];
    uint64_t t = 0;
    size_t rl = 0;
    int err = 0;

    cg_ring_init(r);
    cg_ring_producer_init(&p);
    CHECK(cg_ring_post(r, &p, req, sizeof(req), &t) == 0);
    r->completed = 2u;                                       /* a reply to a request never posted */
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->completed = 1u;
    r->slot[0].rep_ticket = 9u;
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->slot[0].rep_ticket = 0u;
    r->slot[0].rep_len = CG_RING_REP_CAP + 1u;
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->slot[0].rep_len = 16u;
    r->slot[0].rep_error = EINVAL;                           /* error and bytes */
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->slot[0].rep_len = 0u;
    r->slot[0].rep_error = -1;
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->slot[0].rep_error = 0;                                /* neither error nor bytes */
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == EPROTO);
    r->slot[0].rep_len = 16u;
    CHECK(cg_ring_poll_reply(r, &p, t, rep, sizeof(rep), &rl, &err) == 0);
}

/* ---- two threads, pipelined ---- */

typedef struct {
    uint64_t n;
    int failures;
} stress_t;

static void *consumer_main(void *arg)
{
    stress_t *st = (stress_t *)arg;
    cg_ring_consumer_t c;
    uint8_t buf[CG_RING_REQ_CAP];
    uint64_t served = 0;
    cg_ring_consumer_init(&c);
    while (served < st->n) {
        uint64_t t = 0;
        size_t len = 0;
        const int e = cg_ring_take(&g_ring, &c, buf, sizeof(buf), &len, &t);
        if (e == EAGAIN) { (void)sched_yield(); continue; }
        if (e != 0 || t != served || len < 8u) { (void)__atomic_add_fetch(&st->failures, 1, __ATOMIC_RELAXED); return NULL; }
        uint64_t echo;
        memcpy(&echo, buf, sizeof(echo));
        if (echo != t || !same(buf + 8, len - 8u, t)) (void)__atomic_add_fetch(&st->failures, 1, __ATOMIC_RELAXED);
        echo = ~echo;
        if (cg_ring_complete(&g_ring, &c, t, &echo, sizeof(echo), 0) != 0) {
            (void)__atomic_add_fetch(&st->failures, 1, __ATOMIC_RELAXED);
            return NULL;
        }
        served++;
    }
    return NULL;
}

static void test_two_threads(uint64_t n)
{
    stress_t st;
    pthread_t th;
    cg_ring_producer_t p;
    uint8_t req[256];
    uint64_t posted = 0, read = 0;
    int bad = 0;
    st.n = n;
    st.failures = 0;
    cg_ring_init(&g_ring);
    cg_ring_producer_init(&p);
    CHECK(pthread_create(&th, NULL, consumer_main, &st) == 0);
    while (read < n && !bad) {
        uint64_t t = 0;
        uint64_t rep = 0;
        size_t rl = 0;
        int err = 0, e;
        if (posted < n) {
            const size_t len = 8u + (size_t)(posted % 200u);
            memcpy(req, &posted, sizeof(posted));
            fill(req + 8, len - 8u, posted);
            e = cg_ring_post(&g_ring, &p, req, len, &t);
            if (e == 0) { if (t != posted) bad = 1; posted++; continue; }
            if (e != EAGAIN) { bad = 1; break; }
        }
        e = cg_ring_poll_reply(&g_ring, &p, read, &rep, sizeof(rep), &rl, &err);
        if (e == EAGAIN) {
            if (__atomic_load_n(&st.failures, __ATOMIC_RELAXED) != 0) { bad = 1; break; } /* consumer gave up */
            (void)sched_yield();
            continue;
        }
        if (e != 0 || rl != sizeof(rep) || err != 0 || rep != ~read) { bad = 1; break; }
        read++;
    }
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(!bad);
    CHECK(__atomic_load_n(&st.failures, __ATOMIC_RELAXED) == 0);
    CHECK_EQ_U64(read, n);
    printf("test_ring: %llu requests through %u slots on two threads\n", (unsigned long long)n, CG_RING_SLOTS);
}

int main(int argc, char **argv)
{
    const uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 10) : 20000u;
    RUN(test_header);
    RUN(test_round_trip);
    RUN(test_limits_and_wrap);
    RUN(test_hostile_producer);
    RUN(test_hostile_consumer);
    test_two_threads(n);
    TEST_MAIN_END("test_ring");
}
