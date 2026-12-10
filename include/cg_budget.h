/* Client deadlines (Swiss-clock P0-06). One absolute run deadline on the monotonic clock plus one
 * deadline per phase (connect, a batch's BUSY retries, control requests). Before every sleep, IPC
 * call, retry and control request the client asks how much time it may still spend:
 * min(run deadline, phase deadline, the operation's own limit) - now. Nothing is started that the
 * budget cannot cover, and the client never sleeps towards a send time that lies beyond it.
 * Portable (no QNX API): the decisions are unit-tested on the host; cg_replay applies them. */
#ifndef CG_BUDGET_H
#define CG_BUDGET_H

#include <stdint.h>

typedef struct {
    uint64_t run_deadline_ns;    /* absolute, CLOCK_MONOTONIC */
    uint64_t phase_deadline_ns;  /* absolute; UINT64_MAX = no phase limit */
} cg_budget_t;

typedef enum {
    CG_BUDGET_OK = 0,
    CG_BUDGET_EXPIRED            /* nothing may start: report a deadline, do not sleep or send */
} cg_budget_status_t;

void cg_budget_init(cg_budget_t *b, uint64_t run_deadline_ns);
/* phase deadline = now + limit (saturating), never later than the run deadline; limit 0 = none */
void cg_budget_set_phase(cg_budget_t *b, uint64_t now_ns, uint64_t phase_limit_ns);
void cg_budget_clear_phase(cg_budget_t *b);
/* Time a bounded operation may take from now: min(local_ns, time left). EXPIRED if none is left. */
cg_budget_status_t cg_budget_clip(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns);
/* May the client wait until `target` (a send time)? EXPIRED if target is past the deadlines:
 * then it must not start the sleep at all (T24). A target already in the past is OK (send now). */
cg_budget_status_t cg_budget_sleep_target(const cg_budget_t *b, uint64_t now_ns, uint64_t target_ns);

/* Begin a batch without a retry phase. Start the BUSY phase only on its first BUSY reply. */
void cg_budget_on_busy(cg_budget_t *b, uint32_t attempt, uint64_t now_ns, uint64_t busy_limit_ns);
/* A zero retry pause is valid, not an expired budget. A retry at the deadline is never started. */
cg_budget_status_t cg_budget_retry(const cg_budget_t *b, uint64_t now_ns, uint32_t attempt,
                                  uint32_t retries, uint64_t pause_ns, uint64_t *out_ns);
/* Do not start an IPC operation with less than min(1ms, configured limit) remaining. */
cg_budget_status_t cg_budget_ipc(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns);
#endif /* CG_BUDGET_H */
