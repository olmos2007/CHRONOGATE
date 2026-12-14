/* Client deadlines (Swiss-clock P0-06). One absolute run deadline on the monotonic clock plus one
 * deadline per phase (connect, a batch's BUSY retries, control requests). Before every sleep, IPC
 * call, retry and control request the client asks how much time it may still spend:
 * min(run deadline, phase deadline, the operation's own limit) - now. Nothing is started that the
 * budget cannot cover, and the client never sleeps towards a send time that lies beyond it.
 * Portable (no QNX API): the decisions are unit-tested on the host; cg_replay applies them. */
#ifndef CG_BUDGET_H
#define CG_BUDGET_H

#include <stdint.h>

/* A phase limit is explicit (V3.3 stage C, R32-01): UNLIMITED, or LIMITED to ns from now, where
 * LIMITED 0 is a phase that has already expired. There is no "0 means no limit" anywhere. */
typedef enum {
    CG_LIMIT_UNLIMITED = 0,
    CG_LIMIT_LIMITED = 1
} cg_limit_kind_t;
typedef struct {
    cg_limit_kind_t kind;
    uint64_t ns;                 /* LIMITED only */
} cg_limit_t;
cg_limit_t cg_limit_unlimited(void);
cg_limit_t cg_limit_after(uint64_t ns);

typedef struct {
    uint64_t run_deadline_ns;    /* absolute, CLOCK_MONOTONIC; UINT64_MAX = no run limit */
    uint64_t phase_deadline_ns;  /* absolute; meaningful only when phase_limited */
    int      phase_limited;
} cg_budget_t;

typedef enum {
    CG_BUDGET_OK = 0,
    CG_BUDGET_EXPIRED            /* nothing may start: report a deadline, do not sleep or send */
} cg_budget_status_t;

/* State of the budget at now: UNLIMITED (neither a run nor a phase deadline), LIMITED, EXPIRED. */
typedef enum {
    CG_BUDGET_STATE_UNLIMITED = 0,
    CG_BUDGET_STATE_LIMITED,
    CG_BUDGET_STATE_EXPIRED
} cg_budget_state_t;
cg_budget_state_t cg_budget_state(const cg_budget_t *b, uint64_t now_ns);
const char *cg_budget_state_name(cg_budget_state_t s);

void cg_budget_init(cg_budget_t *b, uint64_t run_deadline_ns);
/* phase deadline = now + limit (saturating), never later than the run deadline */
void cg_budget_set_phase(cg_budget_t *b, uint64_t now_ns, cg_limit_t phase_limit);
void cg_budget_clear_phase(cg_budget_t *b);
/* Time a bounded operation may take from now: min(local_ns, time left). EXPIRED if none is left. */
cg_budget_status_t cg_budget_clip(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns);
/* May the client wait until `target` (a send time)? EXPIRED if target is past the deadlines:
 * then it must not start the sleep at all (T24). A target already in the past is OK (send now). */
cg_budget_status_t cg_budget_sleep_target(const cg_budget_t *b, uint64_t now_ns, uint64_t target_ns);

/* Begin a batch without a retry phase. Start the BUSY phase only on its first BUSY reply, with the
 * same meaning of the limit as cg_budget_set_phase (LIMITED 0: no time for a retry). */
void cg_budget_on_busy(cg_budget_t *b, uint32_t attempt, uint64_t now_ns, cg_limit_t busy_limit);
/* Pause before the retry that follows BUSY reply number `attempt` (1-based) of one batch. With
 * max_ns > base_ns the pause doubles after every BUSY reply up to max_ns (backoff); otherwise it is
 * base_ns every time. A zero base stays an immediate retry. Saturating, never overflows. */
uint64_t cg_busy_pause(uint64_t base_ns, uint64_t max_ns, uint32_t attempt);
/* Sum of the pauses of `retries` retries (saturating): how long a batch can wait for the monitor
 * to take it, not counting the round trips. */
uint64_t cg_busy_cover(uint64_t base_ns, uint64_t max_ns, uint32_t retries);
/* A zero retry pause is valid, not an expired budget. A retry at the deadline is never started. */
cg_budget_status_t cg_budget_retry(const cg_budget_t *b, uint64_t now_ns, uint32_t attempt,
                                  uint32_t retries, uint64_t pause_ns, uint64_t *out_ns);
/* Do not start an IPC operation with less than min(1ms, configured limit) remaining. */
cg_budget_status_t cg_budget_ipc(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns);
#endif /* CG_BUDGET_H */
