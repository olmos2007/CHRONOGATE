#include "cg_budget.h"

#include <stddef.h>

cg_limit_t cg_limit_unlimited(void)
{
    cg_limit_t l;
    l.kind = CG_LIMIT_UNLIMITED;
    l.ns = 0;
    return l;
}

cg_limit_t cg_limit_after(uint64_t ns)
{
    cg_limit_t l;
    l.kind = CG_LIMIT_LIMITED;
    l.ns = ns;
    return l;
}

static uint64_t earliest(const cg_budget_t *b)
{
    if (!b->phase_limited) return b->run_deadline_ns;
    return b->phase_deadline_ns < b->run_deadline_ns ? b->phase_deadline_ns : b->run_deadline_ns;
}

cg_budget_state_t cg_budget_state(const cg_budget_t *b, uint64_t now_ns)
{
    if (!b->phase_limited && b->run_deadline_ns == UINT64_MAX) return CG_BUDGET_STATE_UNLIMITED;
    return now_ns >= earliest(b) ? CG_BUDGET_STATE_EXPIRED : CG_BUDGET_STATE_LIMITED;
}

const char *cg_budget_state_name(cg_budget_state_t s)
{
    switch (s) {
    case CG_BUDGET_STATE_UNLIMITED: return "UNLIMITED";
    case CG_BUDGET_STATE_LIMITED: return "LIMITED";
    case CG_BUDGET_STATE_EXPIRED: return "EXPIRED";
    default: return "UNKNOWN";
    }
}

void cg_budget_init(cg_budget_t *b, uint64_t run_deadline_ns)
{
    b->run_deadline_ns = run_deadline_ns;
    b->phase_deadline_ns = UINT64_MAX;
    b->phase_limited = 0;
}

void cg_budget_set_phase(cg_budget_t *b, uint64_t now_ns, cg_limit_t phase_limit)
{
    uint64_t d;
    if (phase_limit.kind == CG_LIMIT_UNLIMITED) { cg_budget_clear_phase(b); return; }
    d = now_ns > UINT64_MAX - phase_limit.ns ? UINT64_MAX : now_ns + phase_limit.ns;
    b->phase_deadline_ns = d < b->run_deadline_ns ? d : b->run_deadline_ns;
    b->phase_limited = 1;
}

void cg_budget_clear_phase(cg_budget_t *b)
{
    b->phase_deadline_ns = UINT64_MAX;
    b->phase_limited = 0;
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

void cg_budget_on_busy(cg_budget_t *b, uint32_t attempt, uint64_t now_ns, cg_limit_t busy_limit)
{
    if (attempt == 1u) cg_budget_set_phase(b, now_ns, busy_limit);
}

uint64_t cg_busy_pause(uint64_t base_ns, uint64_t max_ns, uint32_t attempt)
{
    uint64_t p = base_ns;
    if (base_ns == 0u || max_ns <= base_ns) return base_ns; /* also bounds the loop: p doubles to max_ns */
    for (uint32_t k = 1u; k < attempt && p < max_ns; ++k) p = p > max_ns / 2u ? max_ns : p * 2u;
    return p;
}

uint64_t cg_busy_cover(uint64_t base_ns, uint64_t max_ns, uint32_t retries)
{
    uint64_t sum = 0;
    if (base_ns == 0u) return 0u;
    for (uint32_t k = 1u; k <= retries; ++k) {
        const uint64_t p = cg_busy_pause(base_ns, max_ns, k);
        if (p > UINT64_MAX - sum) return UINT64_MAX;
        sum += p;
        if (p == (max_ns > base_ns ? max_ns : base_ns)) { /* constant from here on */
            const uint64_t left = (uint64_t)(retries - k);
            if (p != 0u && left > (UINT64_MAX - sum) / p) return UINT64_MAX;
            return sum + left * p;
        }
    }
    return sum;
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
