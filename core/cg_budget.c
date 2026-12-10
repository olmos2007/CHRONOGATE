#include "cg_budget.h"

#include <stddef.h>

static uint64_t earliest(const cg_budget_t *b)
{
    return b->phase_deadline_ns < b->run_deadline_ns ? b->phase_deadline_ns : b->run_deadline_ns;
}

void cg_budget_init(cg_budget_t *b, uint64_t run_deadline_ns)
{
    b->run_deadline_ns = run_deadline_ns;
    b->phase_deadline_ns = UINT64_MAX;
}

void cg_budget_set_phase(cg_budget_t *b, uint64_t now_ns, uint64_t phase_limit_ns)
{
    uint64_t d;
    if (phase_limit_ns == 0u) { b->phase_deadline_ns = UINT64_MAX; return; }
    d = now_ns > UINT64_MAX - phase_limit_ns ? UINT64_MAX : now_ns + phase_limit_ns;
    b->phase_deadline_ns = d < b->run_deadline_ns ? d : b->run_deadline_ns;
}

void cg_budget_clear_phase(cg_budget_t *b)
{
    b->phase_deadline_ns = UINT64_MAX;
}

cg_budget_status_t cg_budget_clip(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns)
{
    const uint64_t end = earliest(b);
    uint64_t left;
    if (out_ns != NULL) *out_ns = 0;
    if (now_ns >= end) return CG_BUDGET_EXPIRED;
    left = end - now_ns;
    if (out_ns != NULL) *out_ns = local_ns < left ? local_ns : left;
    return (local_ns == 0u) ? CG_BUDGET_EXPIRED : CG_BUDGET_OK;
}

cg_budget_status_t cg_budget_sleep_target(const cg_budget_t *b, uint64_t now_ns, uint64_t target_ns)
{
    const uint64_t end = earliest(b);
    if (now_ns >= end) return CG_BUDGET_EXPIRED;
    return target_ns >= end ? CG_BUDGET_EXPIRED : CG_BUDGET_OK;
}

void cg_budget_on_busy(cg_budget_t *b, uint32_t attempt, uint64_t now_ns, uint64_t busy_limit_ns)
{
    if (attempt == 1u) {
        if (busy_limit_ns == 0u) b->phase_deadline_ns = now_ns;
        else cg_budget_set_phase(b, now_ns, busy_limit_ns);
    }
}

cg_budget_status_t cg_budget_retry(const cg_budget_t *b, uint64_t now_ns, uint32_t attempt,
                                  uint32_t retries, uint64_t pause_ns, uint64_t *out_ns)
{
    const uint64_t end = earliest(b);
    if (out_ns != NULL) *out_ns = 0;
    if (attempt > retries || now_ns >= end || pause_ns >= end - now_ns) return CG_BUDGET_EXPIRED;
    if (out_ns != NULL) *out_ns = pause_ns;
    return CG_BUDGET_OK;
}

cg_budget_status_t cg_budget_ipc(const cg_budget_t *b, uint64_t now_ns, uint64_t local_ns, uint64_t *out_ns)
{
    uint64_t t = 0;
    const uint64_t min_ns = local_ns < UINT64_C(1000000) ? local_ns : UINT64_C(1000000);
    if (out_ns != NULL) *out_ns = 0;
    if (cg_budget_clip(b, now_ns, local_ns, &t) != CG_BUDGET_OK || t < min_ns) return CG_BUDGET_EXPIRED;
    if (out_ns != NULL) *out_ns = t;
    return CG_BUDGET_OK;
}
