#include "cg_alignment.h"

#include <string.h>

static uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0u; }
static uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
static uint64_t absdiff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
static void ledger_clear(cg_align_member_t *m);

void cg_align_init(cg_align_group_t *g, const cg_group_config_t *gc, const cg_config_t *cfg)
{
    memset(g, 0, sizeof(*g));
    g->group_id = gc->id;
    g->reference_source = gc->reference_source;
    g->max_skew_ns = gc->max_skew_ns;
    g->timeout_ns = gc->timeout_ns;
    g->reclaim_on_full = cfg->overflow_policy == CG_OVERFLOW_BACKPRESSURE;
    g->next_window_id = 1;
    g->member_count = gc->member_count;
    {
        const cg_source_config_t *rc = cg_config_find_source(cfg, gc->reference_source);
        g->ref_max_lateness_ns = rc != NULL ? rc->max_lateness_ns : 0u;
    }
    for (uint32_t i = 0; i < gc->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        const cg_source_config_t *sc = cg_config_find_source(cfg, gc->member_source[i]);
        m->source_id = gc->member_source[i];
        m->tolerance_ns = gc->member_tolerance_ns[i];
        m->max_lateness_ns = sc != NULL ? sc->max_lateness_ns : 0u;
        m->retention_ns = sc != NULL ? sc->retention_ns : UINT64_MAX;
    }
}

void cg_align_reset_runtime(cg_align_group_t *g)
{
    for (uint32_t i = 0; i < g->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        m->count = 0;
        m->has_latest = 0;
        m->latest_ns = 0;
        m->has_closed_horizon = 0;
        m->closed_horizon_ns = 0;
        ledger_clear(m);
    }
    g->pending_count = 0;
    g->has_closed = 0;
    g->last_closed_ref_ns = 0;
    g->ref_has_latest = 0;
    g->ref_latest_ns = 0;
    g->next_window_id = 1; /* a window is identified by (session, group, window_id) */
}

int cg_align_member_index(const cg_align_group_t *g, uint32_t source_id)
{
    for (uint32_t i = 0; i < g->member_count; ++i) {
        if (g->members[i].source_id == source_id) return (int)i;
    }
    return -1;
}

uint32_t cg_align_free_slots(const cg_align_group_t *g, int member_index)
{
    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return 0;
    return CG_SOURCE_BUFFER_CAPACITY - g->members[member_index].count;
}

uint32_t cg_align_pending_free(const cg_align_group_t *g)
{
    return CG_MAX_PENDING_WINDOWS - g->pending_count;
}

uint32_t cg_align_depth(const cg_align_group_t *g)
{
    uint32_t d = 0;
    for (uint32_t i = 0; i < g->member_count; ++i) d += g->members[i].count;
    return d;
}

uint32_t cg_align_capacity(const cg_align_group_t *g)
{
    return g->member_count * CG_SOURCE_BUFFER_CAPACITY;
}

/* ---------------- sample buffer ---------------- */

/* first index with samples[i].t_ns > t */
static uint32_t upper_bound(const cg_align_member_t *m, uint64_t t)
{
    uint32_t lo = 0, hi = m->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (m->samples[mid].t_ns <= t) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

static void evict_at(cg_align_member_t *m, uint32_t i)
{
    if (i >= m->count) return;
    memmove(&m->samples[i], &m->samples[i + 1u], (size_t)(m->count - i - 1u) * sizeof(cg_sample_t));
    m->count--;
}

/* ---------------- loss ledger (V3.3, N32-01) ---------------- */

static void ledger_clear(cg_align_member_t *m)
{
    m->ledger_count = 0;
    memset(m->ledger, 0, sizeof(m->ledger));
}

static void ledger_remove(cg_align_member_t *m, uint32_t i)
{
    if (i >= m->ledger_count) return;
    memmove(&m->ledger[i], &m->ledger[i + 1u], (size_t)(m->ledger_count - i - 1u) * sizeof(cg_loss_entry_t));
    m->ledger_count--;
}

/* Record one lost sample with capture time t. The per-reason counter is exact; the interval record
 * may widen. Order of preference: absorb into an entry of the same reason that already covers t;
 * append; otherwise merge the same-reason pair (the new point included) with the smallest combined
 * span. 32 entries + 1 new point over 4 reasons always contain such a pair. */
static void ledger_add(cg_align_group_t *g, cg_align_member_t *m, uint64_t t, uint32_t reason)
{
    uint32_t bi = CG_LOSS_LEDGER, bj = CG_LOSS_LEDGER; /* bj == CG_LOSS_LEDGER: pair (bi, new point) */
    uint64_t best = UINT64_MAX;
    g->samples_lost[reason]++;
    for (uint32_t i = 0; i < m->ledger_count; ++i) {
        cg_loss_entry_t *e = &m->ledger[i];
        if (e->reason == reason && e->t_lo <= t && t <= e->t_hi) {
            e->count++;
            if (e->t_lo != e->t_hi) e->merged = 1u; /* several points in a wider span */
            return;
        }
    }
    if (m->ledger_count < CG_LOSS_LEDGER) {
        cg_loss_entry_t *e = &m->ledger[m->ledger_count++];
        e->t_lo = t;
        e->t_hi = t;
        e->count = 1;
        e->reason = reason;
        e->merged = 0;
        return;
    }
    for (uint32_t i = 0; i < m->ledger_count; ++i) {
        const cg_loss_entry_t *x = &m->ledger[i];
        if (x->reason == reason) {
            const uint64_t lo = x->t_lo < t ? x->t_lo : t;
            const uint64_t hi = x->t_hi > t ? x->t_hi : t;
            if (hi - lo < best) { best = hi - lo; bi = i; bj = CG_LOSS_LEDGER; }
        }
        for (uint32_t j = i + 1u; j < m->ledger_count; ++j) {
            const cg_loss_entry_t *y = &m->ledger[j];
            uint64_t lo, hi;
            if (y->reason != x->reason) continue;
            lo = x->t_lo < y->t_lo ? x->t_lo : y->t_lo;
            hi = x->t_hi > y->t_hi ? x->t_hi : y->t_hi;
            if (hi - lo < best) { best = hi - lo; bi = i; bj = j; }
        }
    }
    g->ledger_merges++;
    if (bi >= m->ledger_count) return; /* unreachable (pigeonhole); counters stay exact */
    if (bj == CG_LOSS_LEDGER) {
        cg_loss_entry_t *e = &m->ledger[bi];
        if (t < e->t_lo) e->t_lo = t;
        if (t > e->t_hi) e->t_hi = t;
        e->count++;
        e->merged = 1u;
        return;
    }
    {
        cg_loss_entry_t *x = &m->ledger[bi];
        const cg_loss_entry_t *y = &m->ledger[bj];
        if (y->t_lo < x->t_lo) x->t_lo = y->t_lo;
        if (y->t_hi > x->t_hi) x->t_hi = y->t_hi;
        x->count += y->count;
        x->merged = 1u;
        ledger_remove(m, bj);
    }
    {
        cg_loss_entry_t *e = &m->ledger[m->ledger_count++];
        e->t_lo = t;
        e->t_hi = t;
        e->count = 1;
        e->reason = reason;
        e->merged = 0;
    }
}

static void emit_overflow(cg_align_group_t *g, uint32_t source_id, uint64_t t, cg_emitter_t *em)
{
    cg_event_t ev;
    cg_event_init(&ev, CG_EV_QUEUE_OVERFLOW);
    ev.source_id = source_id;
    ev.group_id = g->group_id;
    ev.capture_ns = t;
    ev.map_valid = 1;
    g->overflow_count++;
    cg_emit(em, &ev);
}

/* Is any open window's reference in [lo, hi]? pending[] is sorted by t_ref: one binary search. */
static int pending_in(const cg_align_group_t *g, uint64_t lo, uint64_t hi)
{
    uint32_t a = 0, b = g->pending_count;
    while (a < b) {
        const uint32_t mid = a + (b - a) / 2u;
        if (g->pending[mid].t_ref_ns < lo) a = mid + 1u;
        else b = mid;
    }
    return a < g->pending_count && g->pending[a].t_ref_ns <= hi;
}

/* Is there an open window (or a reference of the batch under admission that will open one) within
 * the member's tolerance of t? */
static int needed(const cg_align_group_t *g, const cg_align_member_t *m, uint64_t t,
                  const uint64_t *refs, uint32_t n_refs)
{
    const uint64_t lo = sat_sub(t, m->tolerance_ns);
    const uint64_t hi = sat_add(t, m->tolerance_ns);
    if (pending_in(g, lo, hi)) return 1;
    for (uint32_t i = 0; i < n_refs; ++i) {
        if (refs[i] >= lo && refs[i] <= hi) return 1;
    }
    return 0;
}

/* W_ref = latest accepted reference of this generation - the reference's max_lateness. */
static int ref_watermark(const cg_align_group_t *g, uint64_t *w)
{
    if (!g->ref_has_latest) return 0;
    *w = sat_sub(g->ref_latest_ns, g->ref_max_lateness_ns);
    return 1;
}

/* THE usefulness rule (docs/protocol.md "Sample lifecycle"). Every lifecycle decision - admission,
 * commit, late arrival, retention, overflow victims - goes through it.
 *   USEFUL             an open window or a batch reference needs it, or t + tol > F where an
 *                      on-time future reference r in (F, t + tol] could select it;
 *   EXCLUDED           t + tol <= c (last closed reference): references <= c are refused, for ever;
 *   CONTRACT_EXCLUDED  t + tol < W_ref: only a reference breaking its lateness contract could use it.
 * c and W_ref only grow within a generation, so EXCLUDED is final. */
static cg_usefulness_t classify(const cg_align_group_t *g, const cg_align_member_t *m, uint64_t t,
                                const uint64_t *refs, uint32_t n_refs)
{
    const uint64_t reach = sat_add(t, m->tolerance_ns);
    uint64_t w;
    if (needed(g, m, t, refs, n_refs)) return CG_USE_USEFUL;
    if (g->has_closed && reach <= g->last_closed_ref_ns) return CG_USE_EXCLUDED;
    if (ref_watermark(g, &w) && reach < w) return CG_USE_CONTRACT_EXCLUDED;
    return CG_USE_USEFUL;
}

static int retention_late(const cg_align_member_t *m, uint64_t t)
{
    return m->has_latest && m->latest_ns > m->retention_ns && t < m->latest_ns - m->retention_ns;
}

typedef enum {
    KEEP = 0,       /* store / keep buffered */
    KEEP_SPARE,     /* CONTRACT_EXCLUDED: kept while there is room, the first to give up (CONTRACT) */
    DROP_SILENT,    /* EXCLUDED: no window can ever use it, nothing is lost */
    DROP_RECORDED   /* retention horizon: leaves with a ledger entry (*reason) */
} decision_t;

/* One decision for an arriving sample and for a buffered one. A contract-excluded sample is not
 * dropped while memory allows: it can only help a reference that breaks its lateness contract, so
 * it is the first victim of a full buffer (with a CONTRACT ledger entry), never silently lost. */
static decision_t decide(const cg_align_group_t *g, const cg_align_member_t *m, uint64_t t,
                         const uint64_t *refs, uint32_t n_refs, uint32_t *reason)
{
    const cg_usefulness_t u = classify(g, m, t, refs, n_refs);
    if (u == CG_USE_EXCLUDED) return DROP_SILENT;
    if (!needed(g, m, t, refs, n_refs) && retention_late(m, t)) {
        *reason = u == CG_USE_CONTRACT_EXCLUDED ? CG_LOSS_CONTRACT : CG_LOSS_RETENTION;
        return DROP_RECORDED;
    }
    if (u == CG_USE_CONTRACT_EXCLUDED) {
        *reason = CG_LOSS_CONTRACT;
        return KEEP_SPARE;
    }
    return KEEP;
}

cg_usefulness_t cg_align_usefulness(const cg_align_group_t *g, int member_index, uint64_t t)
{
    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return CG_USE_EXCLUDED;
    return classify(g, &g->members[member_index], t, NULL, 0u);
}

static int reclaimable(const cg_align_group_t *g, const cg_align_member_t *m, const cg_sample_t *s, uint64_t now,
                       const uint64_t *extra_refs, uint32_t n_extra)
{
    return sat_add(s->arrival_ns, g->timeout_ns) <= now && !needed(g, m, s->t_ns, extra_refs, n_extra);
}

uint32_t cg_align_reclaimable(const cg_align_group_t *g, int member_index, uint64_t now,
                              const uint64_t *extra_refs, uint32_t n_extra)
{
    const cg_align_member_t *m;
    uint32_t n = 0;
    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return 0;
    m = &g->members[member_index];
    for (uint32_t i = 0; i < m->count; ++i) n += (uint32_t)reclaimable(g, m, &m->samples[i], now, extra_refs, n_extra);
    return n;
}

int cg_align_would_store(const cg_align_group_t *g, int member_index, uint64_t t,
                         const uint64_t *refs, uint32_t n_refs)
{
    uint32_t reason = 0;
    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return 0;
    const decision_t d = decide(g, &g->members[member_index], t, refs, n_refs, &reason);
    return d == KEEP || d == KEEP_SPARE;
}

/* Victim of a full buffer, in this order: an EXCLUDED sample (silent), a CONTRACT_EXCLUDED one, a
 * retention-late one, a reclaimable one (adaptive backpressure only), the oldest (drop_oldest, or
 * defensively if admission was bypassed). Returns the index; *kind: 0 silent, 1 ledger reason,
 * 2 evicted, 3 overflow. */
static uint32_t pick_victim(const cg_align_group_t *g, const cg_align_member_t *m, uint64_t now,
                            const uint64_t *refs, uint32_t n_refs, int *kind, uint32_t *reason)
{
    uint32_t first_contract = CG_SOURCE_BUFFER_CAPACITY, first_ret = CG_SOURCE_BUFFER_CAPACITY;
    for (uint32_t i = 0; i < m->count; ++i) {
        uint32_t r = CG_LOSS_REASON_COUNT;
        const decision_t d = decide(g, m, m->samples[i].t_ns, refs, n_refs, &r);
        if (d == DROP_SILENT) { *kind = 0; return i; }
        if (r == CG_LOSS_CONTRACT && first_contract == CG_SOURCE_BUFFER_CAPACITY) first_contract = i;
        if (d == DROP_RECORDED && r == CG_LOSS_RETENTION && first_ret == CG_SOURCE_BUFFER_CAPACITY) first_ret = i;
    }
    if (first_contract < CG_SOURCE_BUFFER_CAPACITY) { *kind = 1; *reason = CG_LOSS_CONTRACT; return first_contract; }
    if (first_ret < CG_SOURCE_BUFFER_CAPACITY) { *kind = 1; *reason = CG_LOSS_RETENTION; return first_ret; }
    if (g->reclaim_on_full) {
        for (uint32_t i = 0; i < m->count; ++i) {
            if (reclaimable(g, m, &m->samples[i], now, refs, n_refs)) { *kind = 2; *reason = CG_LOSS_EVICTED; return i; }
        }
    }
    *kind = 3;
    *reason = CG_LOSS_OVERFLOW;
    return 0;
}

uint32_t cg_align_room(const cg_align_group_t *g, int member_index, uint64_t now,
                       const uint64_t *refs, uint32_t n_refs)
{
    const cg_align_member_t *m;
    uint32_t n;
    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return 0;
    m = &g->members[member_index];
    n = CG_SOURCE_BUFFER_CAPACITY - m->count;
    for (uint32_t i = 0; i < m->count; ++i) {
        uint32_t r = 0;
        if (decide(g, m, m->samples[i].t_ns, refs, n_refs, &r) != KEEP) n++; /* spare or droppable */
        else if (g->reclaim_on_full && reclaimable(g, m, &m->samples[i], now, refs, n_refs)) n++;
    }
    return n;
}

int cg_align_opens_window(const cg_align_group_t *g, uint64_t t)
{
    if (g->has_closed && t <= g->last_closed_ref_ns) return 0;
    for (uint32_t i = 0; i < g->pending_count; ++i) {
        if (g->pending[i].t_ref_ns == t) return 0;
    }
    return 1;
}

static void insert_sample(cg_align_group_t *g, cg_align_member_t *m, const cg_sample_t *s, uint64_t now,
                          cg_emitter_t *em, const uint64_t *refs, uint32_t n_refs)
{
    uint32_t pos;
    if (m->count >= CG_SOURCE_BUFFER_CAPACITY) {
        int kind = 0;
        uint32_t reason = 0;
        const uint32_t victim = pick_victim(g, m, now, refs, n_refs, &kind, &reason);
        const cg_sample_t *v = &m->samples[victim];
        if (kind == 2) {
            cg_event_t ev;
            cg_event_init(&ev, CG_EV_SAMPLE_EVICTED);
            ev.source_id = m->source_id;
            ev.group_id = g->group_id;
            ev.capture_ns = v->t_ns;
            ev.map_valid = 1;
            ev.sequence = v->sequence;
            ev.boot_id = v->boot_id;
            ev.arrival_ns = now;
            ev.value = sat_sub(now, v->arrival_ns); /* how long it waited */
            g->samples_evicted++;
            cg_emit(em, &ev);
        } else if (kind == 3) {
            emit_overflow(g, m->source_id, v->t_ns, em);
        }
        if (kind != 0) ledger_add(g, m, v->t_ns, reason);
        evict_at(m, victim);
    }
    pos = upper_bound(m, s->t_ns);
    if (pos < m->count) {
        memmove(&m->samples[pos + 1u], &m->samples[pos], (size_t)(m->count - pos) * sizeof(cg_sample_t));
    }
    m->samples[pos] = *s;
    m->count++;
}

/* nearest sample to t; returns 0 if buffer empty */
static int nearest(const cg_align_member_t *m, uint64_t t, const cg_sample_t **out)
{
    uint32_t ub;
    const cg_sample_t *best = NULL;
    if (m->count == 0u) return 0;
    ub = upper_bound(m, t);
    if (ub < m->count) best = &m->samples[ub];
    if (ub > 0u) {
        const cg_sample_t *prev = &m->samples[ub - 1u];
        /* tie -> earlier sample (a test build flips it to show run_diff an implementation change) */
#if defined(CG_TEST_TIE_LATER) && CG_TEST_TIE_LATER
        if (best == NULL || absdiff(prev->t_ns, t) < absdiff(best->t_ns, t)) best = prev;
#else
        if (best == NULL || absdiff(prev->t_ns, t) <= absdiff(best->t_ns, t)) best = prev;
#endif
    }
    /* Equal nominal timestamps can represent distinct accepted frames. Choose
     * the lowest uncertainty at the selected time, independently of insertion
     * order. The bounded buffer makes this scan finite (<= 256 samples). */
    for (uint32_t i = 0; i < m->count; ++i) {
        if (m->samples[i].t_ns == best->t_ns && m->samples[i].unc_ns < best->unc_ns)
            best = &m->samples[i];
    }
    *out = best;
    return 1;
}

static int watermark_passed(const cg_align_member_t *m, uint64_t t)
{
    if (!m->has_latest) return 0;
    return sat_sub(m->latest_ns, m->max_lateness_ns) >= t;
}

/* ---------------- windows ---------------- */

static void count_window(cg_align_group_t *g, const cg_window_record_t *r, cg_align_poll_result_t *pr)
{
    g->windows_closed++;
    g->by_status[r->status]++;
    g->by_reason[r->close_reason]++;
    if (r->evidence < (uint32_t)CG_EVIDENCE_COUNT) g->by_evidence[r->evidence]++;
    if (r->verdict < (uint32_t)CG_VERDICT_COUNT) g->by_verdict[r->verdict]++;
    if (r->close_reason == (uint32_t)CG_CLOSE_TIMEOUT) g->windows_timed_out++;
    if (pr != NULL) {
        pr->closed++;
        if (r->close_reason == (uint32_t)CG_CLOSE_TIMEOUT) pr->timed_out++;
    }
}

static void init_record(const cg_align_group_t *g, const cg_window_t *w, cg_close_reason_t reason, uint64_t now,
                        cg_window_record_t *r)
{
    memset(r, 0, sizeof(*r));
    r->window_id = w->window_id;
    r->group_id = g->group_id;
    r->ref_source = g->reference_source;
    r->ref_ns = w->t_ref_ns;
    r->ref_sequence = w->ref_sequence;
    r->ref_boot_id = w->ref_boot_id;
    r->created_arrival_ns = w->created_arrival_ns;
    r->closed_arrival_ns = now;
    r->close_reason = (uint32_t)reason;
    r->members = g->member_count;
}

/* Two largest upper ends and two smallest lower ends, each with the identity of its sample, so that
 * the exact upper skew bound U = max over i != j of (h_i - l_j) is found in O(n) (V3.3, S32-04). */
typedef struct {
    uint64_t hi1, hi2, lo1, lo2;
    int      hi1_id, hi2_id, lo1_id, lo2_id; /* -1 = empty slot */
} extremes_t;

static void extremes_init(extremes_t *x)
{
    x->hi1 = x->hi2 = 0u;
    x->lo1 = x->lo2 = UINT64_MAX;
    x->hi1_id = x->hi2_id = x->lo1_id = x->lo2_id = -1;
}

static void extremes_add(extremes_t *x, int id, uint64_t lo, uint64_t hi)
{
    if (x->hi1_id < 0 || hi > x->hi1) { x->hi2 = x->hi1; x->hi2_id = x->hi1_id; x->hi1 = hi; x->hi1_id = id; }
    else if (x->hi2_id < 0 || hi > x->hi2) { x->hi2 = hi; x->hi2_id = id; }
    if (x->lo1_id < 0 || lo < x->lo1) { x->lo2 = x->lo1; x->lo2_id = x->lo1_id; x->lo1 = lo; x->lo1_id = id; }
    else if (x->lo2_id < 0 || lo < x->lo2) { x->lo2 = lo; x->lo2_id = id; }
}

/* Every difference below is non-negative without a check: hi1 is the largest upper end, so
 * hi1 >= h_k >= l_k for every k; lo1 is the smallest lower end, so lo1 <= l_k <= h_k. */
uint64_t cg_align_exact_upper(uint64_t hi1, int hi1_id, uint64_t hi2, int hi2_id,
                              uint64_t lo1, int lo1_id, uint64_t lo2, int lo2_id)
{
    uint64_t a, b;
    if (hi1_id < 0 || lo1_id < 0 || hi2_id < 0 || lo2_id < 0) return 0u; /* fewer than two samples */
    if (hi1_id != lo1_id) return hi1 - lo1;
    a = hi1 - lo2;
    b = hi2 - lo1;
    return a > b ? a : b;
}

/* Loss significance (docs/protocol.md "Window evidence"): a ledger entry [t_lo, t_hi] of member m
 * matters for the window at r if dist(r, [t_lo, t_hi]) <= min(tol, d_sel), equality included (the
 * tie rule might have chosen the lost sample). CONTRACT entries matter only for a reference that
 * broke its own lateness contract: an on-time reference can never select them. */
static uint32_t loss_flags(const cg_align_member_t *m, const cg_window_t *w, uint64_t limit)
{
    uint32_t flags = 0;
    for (uint32_t i = 0; i < m->ledger_count; ++i) {
        const cg_loss_entry_t *e = &m->ledger[i];
        const uint64_t r = w->t_ref_ns;
        const uint64_t dist = r < e->t_lo ? e->t_lo - r : (r > e->t_hi ? r - e->t_hi : 0u);
        if (dist > limit) continue;
        if (e->reason == (uint32_t)CG_LOSS_CONTRACT) {
            if (!w->ref_late) continue;
            flags |= CG_EVF_CONTRACT;
        } else {
            flags |= CG_EVF_LOSS;
        }
        if (e->merged) flags |= CG_EVF_MERGED;
    }
    return flags;
}

/* Age check, member selection (docs/age_check.md). With the latency between the learned floor and floor + band,
 * a = age - floor bounds the stamp's movement: the true capture time lies in [t + a - band - u, t + a + u],
 * u the uncertainty before the age widened it. A positive a may be a slower transport rather than a clock,
 * so it is not used on the low side: lo = t + min(a, 0) - band - u. Without the check: [t - unc, t + unc]. */
static void true_interval(uint64_t t, uint32_t unc, uint32_t band, int64_t a, uint32_t u, uint64_t *lo, uint64_t *hi)
{
    if (band == 0u) {
        *lo = sat_sub(t, unc);
        *hi = sat_add(t, unc);
        return;
    }
    if (a < 0) {
        const uint64_t ahead = (uint64_t)0 - (uint64_t)a; /* |a|, also for INT64_MIN */
        *lo = sat_sub(sat_sub(t, ahead), (uint64_t)band + u);
        *hi = sat_sub(sat_add(t, u), ahead);
    } else {
        *lo = sat_sub(t, (uint64_t)band + u);
        *hi = sat_add(t, (uint64_t)a + u);
    }
}

/* The smallest distance between the true times of the reference and of a member sample that the age check
 * proves; 0 when neither carries the check (every configuration without age_band is unchanged). */
static uint64_t age_gap(const cg_window_t *w, const cg_sample_t *s)
{
    uint64_t rlo, rhi, mlo, mhi;
    if (w->ref_age_band_ns == 0u && s->age_band_ns == 0u) return 0u;
    true_interval(w->t_ref_ns, w->ref_unc_ns, w->ref_age_band_ns, w->ref_age_dev_ns, w->ref_decl_unc_ns, &rlo, &rhi);
    true_interval(s->t_ns, s->unc_ns, s->age_band_ns, s->age_dev_ns, s->decl_unc_ns, &mlo, &mhi);
    if (rlo > mhi) return rlo - mhi;
    if (mlo > rhi) return mlo - rhi;
    return 0u;
}

static void close_window(cg_align_group_t *g, const cg_window_t *w, cg_close_reason_t reason,
                         uint64_t now, cg_emitter_t *em, cg_align_poll_result_t *pr)
{
    uint64_t t_min = w->t_ref_ns;
    uint64_t t_max = w->t_ref_ns;
    /* bounds of the true times: [t - u, t + u] for every selected sample */
    const uint64_t ref_lo = sat_sub(w->t_ref_ns, w->ref_unc_ns);
    const uint64_t ref_hi = sat_add(w->t_ref_ns, w->ref_unc_ns);
    uint64_t lo_max = ref_lo;   /* lower bound L = max(0, max(l_i) - min(h_i)) */
    uint64_t hi_min = ref_hi;
    extremes_t ext;
    uint32_t missing = 0;
    cg_window_record_t rec;
    cg_event_t ev;

    init_record(g, w, reason, now, &rec);
    extremes_init(&ext);
    extremes_add(&ext, 0, ref_lo, ref_hi);
    /* the selection itself, so every number of the decision can be read back from the run */
    cg_event_init(&ev, CG_EV_WINDOW_MEMBER);
    ev.source_id = g->reference_source;
    ev.group_id = g->group_id;
    ev.boot_id = w->ref_boot_id;
    ev.sequence = w->ref_sequence;
    ev.capture_ns = w->t_ref_ns;
    ev.map_valid = 1;
    ev.uncertainty_ns = w->ref_unc_ns;
    ev.ref_ns = w->t_ref_ns;
    ev.value = 0;
    ev.arrival_ns = now;
    ev.window_id = w->window_id;
    ev.close_reason = (uint32_t)reason;
    cg_emit(em, &ev);
    for (uint32_t i = 0; i < g->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        const cg_sample_t *best = NULL;
        const int found = nearest(m, w->t_ref_ns, &best);
        const uint64_t win_end = sat_add(w->t_ref_ns, m->tolerance_ns);
        const uint64_t d = found ? absdiff(best->t_ns, w->t_ref_ns) : 0u;

        int selected = found && d <= m->tolerance_ns;
        uint64_t age_out = 0;
        if (selected) {
            age_out = age_gap(w, best);
            if (age_out > m->tolerance_ns) selected = 0; /* proven outside its tolerance: no match */
            else age_out = 0;
        }

        rec.evidence_flags |= loss_flags(m, w, selected ? d : m->tolerance_ns);
        if ((reason == CG_CLOSE_OVERFLOW || reason == CG_CLOSE_DISCONNECT) && !watermark_passed(m, win_end))
            rec.evidence_flags |= CG_EVF_EARLY_CLOSE;
        if (selected) {
            const uint64_t lo = sat_sub(best->t_ns, best->unc_ns);
            const uint64_t hi = sat_add(best->t_ns, best->unc_ns);
            if (best->t_ns < t_min) t_min = best->t_ns;
            if (best->t_ns > t_max) t_max = best->t_ns;
            if (lo > lo_max) lo_max = lo;
            if (hi < hi_min) hi_min = hi;
            extremes_add(&ext, (int)i + 1, lo, hi);
            rec.matched++;
            cg_event_init(&ev, CG_EV_WINDOW_MEMBER);
            ev.source_id = m->source_id;
            ev.group_id = g->group_id;
            ev.boot_id = best->boot_id;
            ev.sequence = best->sequence;
            ev.capture_ns = best->t_ns;
            ev.map_valid = 1;
            ev.uncertainty_ns = best->unc_ns;
            ev.ref_ns = w->t_ref_ns;
            ev.value = d;
            ev.arrival_ns = now;
            ev.window_id = w->window_id;
            ev.close_reason = (uint32_t)reason;
            cg_emit(em, &ev);
        } else {
            missing++;
            if (reason != CG_CLOSE_READY && !watermark_passed(m, win_end)) {
                /* not ready: the full receive-time budget ran out (TIMEOUT), or the window was closed
                 * early by FLUSH / OVERFLOW / DISCONNECT (close_reason says which) */
                cg_event_init(&ev, reason == CG_CLOSE_TIMEOUT ? CG_EV_WINDOW_TIMEOUT : CG_EV_MEMBER_NOT_READY);
                ev.value = sat_sub(now, w->created_arrival_ns);
            } else if (!found) {
                cg_event_init(&ev, CG_EV_MISSING_SAMPLE);
            } else {
                cg_event_init(&ev, CG_EV_NO_MATCH_IN_WINDOW);
                ev.value = d;
                ev.capture_ns = best->t_ns;
                ev.sequence = best->sequence;
                ev.map_valid = 1;
                /* d within the tolerance: the age check excluded it; the smallest true distance it proves */
                ev.uncertainty_ns = age_out > UINT32_MAX ? UINT32_MAX : (uint32_t)age_out;
            }
            ev.source_id = m->source_id;
            ev.group_id = g->group_id;
            ev.ref_ns = w->t_ref_ns;
            ev.arrival_ns = now;
            ev.window_id = w->window_id;
            ev.close_reason = (uint32_t)reason;
            cg_emit(em, &ev);
        }
        if (!m->has_closed_horizon || win_end > m->closed_horizon_ns) {
            m->closed_horizon_ns = win_end;
            m->has_closed_horizon = 1;
        }
    }

    if (missing == 0u) {
        const uint64_t skew = t_max - t_min;
        const uint64_t upper = cg_align_exact_upper(ext.hi1, ext.hi1_id, ext.hi2, ext.hi2_id,
                                                    ext.lo1, ext.lo1_id, ext.lo2, ext.lo2_id);
        const uint64_t lower = lo_max > hi_min ? lo_max - hi_min : 0u;
        if (lower > g->max_skew_ns) {
            cg_event_init(&ev, CG_EV_SKEW_EXCEEDED);
            rec.status = CG_WSTATUS_SKEW_EXCEEDED;
        } else if (upper > g->max_skew_ns) {
            cg_event_init(&ev, CG_EV_SKEW_UNCERTAIN);
            rec.status = CG_WSTATUS_SKEW_UNCERTAIN;
        } else {
            cg_event_init(&ev, CG_EV_ALIGN_OK);
            rec.status = CG_WSTATUS_OK;
        }
        ev.value = skew;
        ev.uncertainty_ns = upper - skew > UINT32_MAX ? UINT32_MAX : (uint32_t)(upper - skew);
        rec.skew_valid = 1u;
        rec.skew_ns = skew;
        rec.skew_lower_ns = lower;
        rec.skew_upper_ns = upper;
    } else {
        cg_event_init(&ev, CG_EV_ALIGN_INCOMPLETE);
        ev.value = missing;
        rec.status = CG_WSTATUS_INCOMPLETE;
    }
    rec.pressure = (rec.evidence_flags & (CG_EVF_LOSS | CG_EVF_CONTRACT)) != 0u;
    rec.evidence = rec.evidence_flags == 0u ? CG_EVIDENCE_COMPLETE : CG_EVIDENCE_PARTIAL;
    rec.verdict = cg_window_verdict(rec.status, rec.evidence);
    ev.source_id = g->reference_source;
    ev.group_id = g->group_id;
    ev.ref_ns = w->t_ref_ns;
    ev.capture_ns = w->t_ref_ns;
    ev.map_valid = 1;
    ev.sequence = w->ref_sequence;
    ev.boot_id = w->ref_boot_id;
    ev.arrival_ns = now;
    ev.window_id = w->window_id;
    ev.close_reason = (uint32_t)reason;
    cg_emit(em, &ev);

    if (!g->has_closed || w->t_ref_ns > g->last_closed_ref_ns) g->last_closed_ref_ns = w->t_ref_ns;
    g->has_closed = 1;
    count_window(g, &rec, pr);
    cg_emit_window(em, &rec);
}

/* After windows closed: drop buffered samples the lifecycle rule no longer keeps (silently if
 * EXCLUDED, with a ledger entry otherwise), then prune ledger entries no open or future window can
 * reach: t_hi + tol <= c and no pending reference within [t_lo - tol, t_hi + tol]. */
static void apply_retention(cg_align_group_t *g)
{
    for (uint32_t i = 0; i < g->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        uint32_t n = 0;
        for (uint32_t j = 0; j < m->count; ++j) {
            uint32_t reason = 0;
            const decision_t d = decide(g, m, m->samples[j].t_ns, NULL, 0u, &reason);
            if (d == KEEP || d == KEEP_SPARE) { m->samples[n++] = m->samples[j]; continue; }
            if (d == DROP_RECORDED) ledger_add(g, m, m->samples[j].t_ns, reason);
        }
        m->count = n;
        if (g->has_closed) {
            n = 0;
            for (uint32_t j = 0; j < m->ledger_count; ++j) {
                const cg_loss_entry_t *e = &m->ledger[j];
                const uint64_t reach = sat_add(e->t_hi, m->tolerance_ns);
                if (reach <= g->last_closed_ref_ns && !pending_in(g, sat_sub(e->t_lo, m->tolerance_ns), reach)) continue;
                m->ledger[n++] = *e;
            }
            m->ledger_count = n;
        }
    }
}

/* Advance receive-time deadlines BEFORE accepting a new batch. No retention here:
 * a reference in the incoming batch may still need an existing sample. The deadline
 * is exclusive (arrival >= deadline cannot contribute). */
void cg_align_expire(cg_align_group_t *g, uint64_t now, cg_emitter_t *em)
{
    uint32_t keep = 0;
    for (uint32_t wi = 0; wi < g->pending_count; ++wi) {
        const cg_window_t w = g->pending[wi];
        if (now >= sat_add(w.created_arrival_ns, g->timeout_ns))
            close_window(g, &w, CG_CLOSE_TIMEOUT, now, em, NULL);
        else g->pending[keep++] = w;
    }
    g->pending_count = keep;
}

cg_align_poll_result_t cg_align_poll(cg_align_group_t *g, uint64_t now, cg_align_force_t force, cg_emitter_t *em)
{
    cg_align_poll_result_t pr = { 0u, 0u };
    uint32_t keep = 0;

    for (uint32_t wi = 0; wi < g->pending_count; ++wi) {
        const cg_window_t w = g->pending[wi];
        int ready = 1;
        cg_close_reason_t reason;
        for (uint32_t i = 0; i < g->member_count; ++i) {
            const cg_align_member_t *m = &g->members[i];
            if (!watermark_passed(m, sat_add(w.t_ref_ns, m->tolerance_ns))) { ready = 0; break; }
        }
        if (now >= sat_add(w.created_arrival_ns, g->timeout_ns)) reason = CG_CLOSE_TIMEOUT;
        else if (ready) reason = CG_CLOSE_READY;
        else if (force == CG_ALIGN_FORCE_FLUSH) reason = CG_CLOSE_FLUSH;
        else if (force == CG_ALIGN_FORCE_DISCONNECT) reason = CG_CLOSE_DISCONNECT;
        else { g->pending[keep++] = w; continue; }
        close_window(g, &w, reason, now, em, &pr);
    }
    g->pending_count = keep;
    apply_retention(g);
    return pr;
}

void cg_align_add_reference(cg_align_group_t *g, const cg_sample_t *s, cg_emitter_t *em)
{
    uint32_t pos;
    cg_event_t ev;
    uint64_t w_ref = 0;
    int late;

    if (g->has_closed && s->t_ns <= g->last_closed_ref_ns) {
        cg_event_init(&ev, CG_EV_LATE_SAMPLE);
        ev.source_id = g->reference_source;
        ev.group_id = g->group_id;
        ev.capture_ns = s->t_ns;
        ev.map_valid = 1;
        ev.sequence = s->sequence;
        ev.boot_id = s->boot_id;
        ev.arrival_ns = s->arrival_ns;
        ev.value = g->last_closed_ref_ns - s->t_ns;
        cg_emit(em, &ev);
        return;
    }
    for (uint32_t i = 0; i < g->pending_count; ++i) {
        if (g->pending[i].t_ref_ns == s->t_ns) return; /* same reference instant already open */
    }
    if (g->pending_count >= CG_MAX_PENDING_WINDOWS) {
        /* drop_oldest policy (with backpressure the core refuses the batch before this point) */
        const cg_window_t oldest = g->pending[0];
        emit_overflow(g, g->reference_source, oldest.t_ref_ns, em);
        memmove(&g->pending[0], &g->pending[1], (size_t)(g->pending_count - 1u) * sizeof(cg_window_t));
        g->pending_count--;
        close_window(g, &oldest, CG_CLOSE_OVERFLOW, s->arrival_ns, em, NULL);
    }
    late = ref_watermark(g, &w_ref) && s->t_ns < w_ref;
    if (late) g->ref_contract_violations++;
    if (!g->ref_has_latest || s->t_ns > g->ref_latest_ns) {
        g->ref_latest_ns = s->t_ns;
        g->ref_has_latest = 1;
    }
    pos = g->pending_count;
    while (pos > 0u && g->pending[pos - 1u].t_ref_ns > s->t_ns) {
        g->pending[pos] = g->pending[pos - 1u];
        --pos;
    }
    g->pending[pos].window_id = g->next_window_id++;
    g->pending[pos].t_ref_ns = s->t_ns;
    g->pending[pos].created_arrival_ns = s->arrival_ns;
    g->pending[pos].ref_sequence = s->sequence;
    g->pending[pos].ref_boot_id = s->boot_id;
    g->pending[pos].ref_unc_ns = s->unc_ns;
    g->pending[pos].ref_late = (uint32_t)late;
    g->pending[pos].ref_age_band_ns = s->age_band_ns;
    g->pending[pos].ref_age_dev_ns = s->age_dev_ns;
    g->pending[pos].ref_decl_unc_ns = s->decl_unc_ns;
    g->pending_count++;
}

void cg_align_add_member_reserved(cg_align_group_t *g, int member_index, const cg_sample_t *s, uint64_t now,
                         cg_emitter_t *em, const uint64_t *refs, uint32_t n_refs)
{
    cg_align_member_t *m;
    uint32_t reason = 0;
    decision_t d;
    cg_event_t ev;

    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return;
    m = &g->members[member_index];

    /* LATE_SAMPLE reports arrival after a window it could have joined closed (or past retention).
     * Whether the sample is kept is a separate decision (V3.3, N32-01): a late sample is stored
     * whenever some admissible future reference may still select it, independently of batching. */
    if ((m->has_closed_horizon && s->t_ns <= m->closed_horizon_ns) || retention_late(m, s->t_ns)) {
        cg_event_init(&ev, CG_EV_LATE_SAMPLE);
        ev.source_id = m->source_id;
        ev.group_id = g->group_id;
        ev.capture_ns = s->t_ns;
        ev.map_valid = 1;
        ev.sequence = s->sequence;
        ev.boot_id = s->boot_id;
        ev.arrival_ns = s->arrival_ns;
        ev.value = m->has_closed_horizon ? sat_sub(m->closed_horizon_ns, s->t_ns) : 0u;
        cg_emit(em, &ev);
    }
    d = decide(g, m, s->t_ns, refs, n_refs, &reason);
    if (d == DROP_RECORDED) ledger_add(g, m, s->t_ns, reason);
    if (d == DROP_SILENT || d == DROP_RECORDED) return;
    insert_sample(g, m, s, now, em, refs, n_refs);
    if (!m->has_latest || s->t_ns > m->latest_ns) {
        m->latest_ns = s->t_ns;
        m->has_latest = 1;
    }
}

void cg_align_add_member(cg_align_group_t *g, int member_index, const cg_sample_t *s, uint64_t now,
                         cg_emitter_t *em)
{
    cg_align_add_member_reserved(g, member_index, s, now, em, NULL, 0u);
}

void cg_align_source_restart(cg_align_group_t *g, int member_index, uint64_t now, cg_emitter_t *em)
{
    for (uint32_t i = 0; i < g->pending_count; ++i) {
        const cg_window_t *w = &g->pending[i];
        cg_window_record_t rec;
        cg_event_t ev;
        cg_event_init(&ev, CG_EV_WINDOW_ABORTED);
        ev.source_id = g->reference_source;
        ev.group_id = g->group_id;
        ev.ref_ns = w->t_ref_ns;
        ev.capture_ns = w->t_ref_ns;
        ev.map_valid = 1;
        ev.sequence = w->ref_sequence;
        ev.boot_id = w->ref_boot_id;
        ev.arrival_ns = now;
        ev.window_id = w->window_id;
        ev.close_reason = (uint32_t)CG_CLOSE_RESTART;
        cg_emit(em, &ev);
        init_record(g, w, CG_CLOSE_RESTART, now, &rec);
        rec.status = CG_WSTATUS_ABORTED;
        rec.evidence = CG_EVIDENCE_UNKNOWN;
        rec.verdict = CG_VERDICT_INDETERMINATE;
        count_window(g, &rec, NULL);
        cg_emit_window(em, &rec);
    }
    g->pending_count = 0;
    if (member_index >= 0 && (uint32_t)member_index < g->member_count) {
        cg_align_member_t *m = &g->members[member_index];
        m->count = 0;
        m->has_latest = 0;
        m->latest_ns = 0;
        m->has_closed_horizon = 0;
        m->closed_horizon_ns = 0;
        ledger_clear(m);
    } else {
        /* a new reference generation: the bound of future references starts again */
        g->has_closed = 0;
        g->last_closed_ref_ns = 0;
        g->ref_has_latest = 0;
        g->ref_latest_ns = 0;
    }
}
