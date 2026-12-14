#include <string.h>
#include "cg_client.h"
/* Client deadline decisions (Swiss-clock P0-06, T24/T29 portable part). On revision 8752375 the
 * client slept until a send time before looking at the run deadline (cg_replay.c:365-369), retried
 * BUSY on its own budget and gave control requests a fresh full timeout each. */
#include "cg_budget.h"
#include "cg_test.h"

#define S UINT64_C(1000000000)
#define MS UINT64_C(1000000)

static void test_sleep_target_beyond_deadline(void)
{
    cg_budget_t b;
    cg_budget_init(&b, 100 * S);
    CHECK(cg_budget_sleep_target(&b, 10 * S, 50 * S) == CG_BUDGET_OK);
    CHECK(cg_budget_sleep_target(&b, 10 * S, 5 * S) == CG_BUDGET_OK);      /* late already: send now */
    CHECK(cg_budget_sleep_target(&b, 10 * S, 100 * S) == CG_BUDGET_EXPIRED); /* T24: do not start the sleep */
    CHECK(cg_budget_sleep_target(&b, 10 * S, 101 * S) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_sleep_target(&b, 100 * S, 50 * S) == CG_BUDGET_EXPIRED); /* nothing left at all */
    /* a phase deadline (e.g. BUSY retries of one batch) counts too */
    cg_budget_set_phase(&b, 10 * S, cg_limit_after(2 * S));
    CHECK(cg_budget_sleep_target(&b, 10 * S, 13 * S) == CG_BUDGET_EXPIRED);
    cg_budget_clear_phase(&b);
    CHECK(cg_budget_sleep_target(&b, 10 * S, 13 * S) == CG_BUDGET_OK);
}

static void test_clip_takes_the_smallest_limit(void)
{
    cg_budget_t b;
    uint64_t t = 0;
    cg_budget_init(&b, 100 * S);
    CHECK(cg_budget_clip(&b, 10 * S, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 2 * S);                                   /* the operation's own limit */
    CHECK(cg_budget_clip(&b, 99 * S, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 1 * S);                                   /* what is left of the run */
    cg_budget_set_phase(&b, 10 * S, cg_limit_after(500 * MS));
    CHECK(cg_budget_clip(&b, 10 * S, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 500 * MS);                                /* what is left of the phase */
    CHECK(cg_budget_clip(&b, 10 * S + 500 * MS, 2 * S, &t) == CG_BUDGET_EXPIRED);
    CHECK_EQ_U64(t, 0);
    cg_budget_clear_phase(&b);
    CHECK(cg_budget_clip(&b, 100 * S, 2 * S, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_clip(&b, 10 * S, 0, &t) == CG_BUDGET_EXPIRED); /* a zero limit is not a budget */
}

static void test_phase_never_extends_the_run(void)
{
    cg_budget_t b;
    uint64_t t = 0;
    cg_budget_init(&b, 100 * S);
    cg_budget_set_phase(&b, 99 * S, cg_limit_after(30 * S));
    CHECK_EQ_U64(b.phase_deadline_ns, 100 * S);
    cg_budget_set_phase(&b, UINT64_MAX - 5u, cg_limit_after(30 * S));         /* saturates, no wrap */
    CHECK_EQ_U64(b.phase_deadline_ns, 100 * S);
    cg_budget_set_phase(&b, 10 * S, cg_limit_unlimited());   /* explicit: no phase limit */
    CHECK_EQ_U64(b.phase_limited, 0);
    CHECK_EQ_U64(cg_budget_state(&b, 10 * S), CG_BUDGET_STATE_LIMITED); /* the run still is */
    cg_budget_init(&b, UINT64_MAX);
    CHECK(cg_budget_clip(&b, UINT64_MAX - 1u, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 1);
}

static void test_retry_contract(void)
{
    cg_budget_t b;
    uint64_t t = 0;
    cg_budget_init(&b, 10 * S);
    CHECK(cg_budget_ipc(&b, S, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 2 * S);
    cg_budget_on_busy(&b, 1, 2 * S, cg_limit_after(S));
    CHECK(cg_budget_ipc(&b, 2 * S, 2 * S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, S);
    cg_budget_on_busy(&b, 2, 2 * S + 500 * MS, cg_limit_after(S));
    CHECK_EQ_U64(b.phase_deadline_ns, 3 * S);
    CHECK(cg_budget_retry(&b, 2 * S, 1, 2, 0, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 0);
    CHECK(cg_budget_retry(&b, 2 * S, 1, 2, 1, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, 1);
    CHECK(cg_budget_retry(&b, 2 * S, 1, 2, UINT64_MAX, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_retry(&b, 2 * S, 3, 2, 0, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_retry(&b, 3 * S, 1, 2, 0, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_retry(&b, 2 * S, 1, 2, S, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_ipc(&b, 3 * S - 1, S, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_ipc(&b, 3 * S - MS, S, &t) == CG_BUDGET_OK);
    CHECK_EQ_U64(t, MS);
    cg_budget_clear_phase(&b);
    cg_budget_on_busy(&b, 1, S, cg_limit_after(0));
    CHECK(cg_budget_retry(&b, S, 1, 2, 0, &t) == CG_BUDGET_EXPIRED);
}

/* R32-01: zero has one meaning. LIMITED 0 has expired at once, through set_phase and on_busy alike;
 * UNLIMITED is a separate value; the state of a budget is UNLIMITED, LIMITED or EXPIRED. */
static void test_zero_has_one_meaning(void)
{
    cg_budget_t a, b;
    uint64_t t = 0;
    cg_budget_init(&a, UINT64_MAX);
    cg_budget_init(&b, UINT64_MAX);
    CHECK_EQ_U64(cg_budget_state(&a, 5 * S), CG_BUDGET_STATE_UNLIMITED);
    cg_budget_set_phase(&a, 5 * S, cg_limit_after(0));
    cg_budget_on_busy(&b, 1, 5 * S, cg_limit_after(0));
    CHECK_EQ_U64(cg_budget_state(&a, 5 * S), CG_BUDGET_STATE_EXPIRED);
    CHECK_EQ_U64(cg_budget_state(&b, 5 * S), CG_BUDGET_STATE_EXPIRED);
    CHECK(cg_budget_retry(&a, 5 * S, 1, 20, 0, &t) == CG_BUDGET_EXPIRED);
    CHECK(cg_budget_retry(&b, 5 * S, 1, 20, 0, &t) == CG_BUDGET_EXPIRED);
    cg_budget_set_phase(&a, 5 * S, cg_limit_unlimited());
    cg_budget_init(&b, UINT64_MAX);
    cg_budget_on_busy(&b, 1, 5 * S, cg_limit_unlimited());
    CHECK_EQ_U64(cg_budget_state(&a, 5 * S), CG_BUDGET_STATE_UNLIMITED);
    CHECK_EQ_U64(cg_budget_state(&b, 5 * S), CG_BUDGET_STATE_UNLIMITED);
    CHECK(cg_budget_retry(&b, 5 * S, 1, 20, 0, &t) == CG_BUDGET_OK);   /* a zero pause is valid */
    cg_budget_set_phase(&a, 5 * S, cg_limit_after(1));
    CHECK_EQ_U64(cg_budget_state(&a, 5 * S), CG_BUDGET_STATE_LIMITED);
    CHECK_EQ_U64(cg_budget_state(&a, 5 * S + 1), CG_BUDGET_STATE_EXPIRED); /* exact deadline: expired */
    CHECK(strcmp(cg_budget_state_name(CG_BUDGET_STATE_EXPIRED), "EXPIRED") == 0);
}

static void test_send_transition(void)
{
    cg_budget_t b;
    uint64_t pause_ns = 99;
    cg_budget_init(&b, 1000);
    CHECK(cg_after_attempt(&b,0,CG_ACK_OK,1,1,1,2,cg_limit_after(10),1,&pause_ns)==CG_SEND_UNKNOWN_OUTCOME);
    CHECK_EQ_U64(pause_ns,0);
    CHECK(cg_after_attempt(&b,1,CG_ACK_INVALID,1,1,1,2,cg_limit_after(10),1,&pause_ns)==CG_SEND_PROTOCOL_ERROR);
    CHECK(cg_after_attempt(&b,1,CG_ACK_BUSY,0,1,1,2,cg_limit_after(10),1,&pause_ns)==CG_SEND_CLOCK_ERROR);
    CHECK(cg_after_attempt(&b,1,CG_ACK_OK,0,1,1,2,cg_limit_after(10),1,&pause_ns)==CG_SEND_DONE);
    CHECK(cg_after_attempt(&b,1,CG_ACK_BUSY,1,1,1,2,cg_limit_after(10),0,&pause_ns)==CG_SEND_RETRY);
    CHECK(cg_after_attempt(&b,1,CG_ACK_BUSY,1,10,2,2,cg_limit_after(10),1,&pause_ns)==CG_SEND_EXHAUSTED);
    CHECK(cg_after_attempt(&b,1,CG_ACK_BUSY,1,10,UINT32_MAX,UINT32_MAX,cg_limit_after(10),0,&pause_ns)==CG_SEND_EXHAUSTED);
}

/* BUSY backoff: the retries of one batch must be able to wait as long as the monitor needs to free
 * buffer space (group timeout + tick), not only `retries` times the base pause. */
static void test_busy_backoff(void)
{
    const uint64_t ms = 1000000u;
    /* fixed pause: no cap, a cap at or below the base, or a zero base */
    for (uint32_t k = 0; k < 40u; ++k) {
        CHECK_EQ_U64(cg_busy_pause(ms, 0, k), ms);
        CHECK_EQ_U64(cg_busy_pause(ms, ms, k), ms);
        CHECK_EQ_U64(cg_busy_pause(0, 50 * ms, k), 0);
    }
    CHECK_EQ_U64(cg_busy_pause(0, 50 * ms, UINT32_MAX), 0);
    /* doubling from the first BUSY, capped */
    CHECK_EQ_U64(cg_busy_pause(ms, 50 * ms, 1), ms);
    CHECK_EQ_U64(cg_busy_pause(ms, 50 * ms, 2), 2 * ms);
    CHECK_EQ_U64(cg_busy_pause(ms, 50 * ms, 6), 32 * ms);
    CHECK_EQ_U64(cg_busy_pause(ms, 50 * ms, 7), 50 * ms);
    CHECK_EQ_U64(cg_busy_pause(ms, 50 * ms, UINT32_MAX), 50 * ms);
    for (uint32_t k = 1; k < 200u; ++k) {   /* monotone, never above the cap */
        CHECK(cg_busy_pause(ms, 50 * ms, k + 1u) >= cg_busy_pause(ms, 50 * ms, k));
        CHECK(cg_busy_pause(ms, 50 * ms, k) <= 50 * ms);
    }
    /* no overflow near the top */
    CHECK_EQ_U64(cg_busy_pause(UINT64_MAX / 2u + 1u, UINT64_MAX, 5), UINT64_MAX);
    CHECK_EQ_U64(cg_busy_pause(3, UINT64_MAX, UINT32_MAX), UINT64_MAX);
    /* cover: the defaults of cg_replay (20 retries, 1 ms, cap = 50 ms tick) wait 763 ms, more than
     * a 300 ms group timeout + 50 ms tick; the old fixed pause waited 20 ms */
    CHECK_EQ_U64(cg_busy_cover(ms, 50 * ms, 20), 763 * ms);
    CHECK_EQ_U64(cg_busy_cover(ms, 0, 20), 20 * ms);
    CHECK_EQ_U64(cg_busy_cover(ms, 50 * ms, 0), 0);
    CHECK_EQ_U64(cg_busy_cover(0, 50 * ms, 100000), 0);
    CHECK_EQ_U64(cg_busy_cover(ms, 50 * ms, 3), 7 * ms);
    CHECK_EQ_U64(cg_busy_cover(UINT64_MAX / 2u, 0, 3), UINT64_MAX);         /* saturates */
    CHECK_EQ_U64(cg_busy_cover(ms, UINT64_MAX, UINT32_MAX), UINT64_MAX);
    for (uint32_t r = 0; r < 100u; ++r) {   /* equals the plain sum */
        uint64_t sum = 0;
        for (uint32_t k = 1; k <= r; ++k) sum += cg_busy_pause(ms, 50 * ms, k);
        CHECK_EQ_U64(cg_busy_cover(ms, 50 * ms, r), sum);
    }
}

int main(void)
{
    RUN(test_busy_backoff);
    RUN(test_send_transition);
    RUN(test_sleep_target_beyond_deadline);
    RUN(test_clip_takes_the_smallest_limit);
    RUN(test_phase_never_extends_the_run);
    RUN(test_retry_contract);
    RUN(test_zero_has_one_meaning);
    TEST_MAIN_END("test_budget");
}
