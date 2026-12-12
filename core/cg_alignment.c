#include "cg_alignment.h"

#include <string.h>

static uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0u; }
static uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
static uint64_t absdiff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
static void forget_lost(cg_align_member_t *m);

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
        forget_lost(m);
    }
    g->pending_count = 0;
    g->has_closed = 0;
    g->last_closed_ref_ns = 0;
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

static void forget_lost(cg_align_member_t *m)
{
    m->lost_total = 0;
    m->lost_head = 0;
    m->has_lost_spill = 0;
    m->lost_spill_max_ns = 0;
}

static void mark_lost(cg_align_member_t *m, uint64_t t)
{
    if (m->lost_total >= CG_LOST_RING) {
        const uint64_t old = m->lost_ring[m->lost_head];
        if (!m->has_lost_spill || old > m->lost_spill_max_ns) m->lost_spill_max_ns = old;
        m->has_lost_spill = 1;
    }
    m->lost_ring[m->lost_head] = t;
    m->lost_head = (m->lost_head + 1u) % CG_LOST_RING;
    m->lost_total++;
}

/* May a dropped sample lie in [lo, hi]? Exact for the last CG_LOST_RING losses, conservative before. */
static int lost_in_span(const cg_align_member_t *m, uint64_t lo, uint64_t hi)
{
    const uint64_t n = m->lost_total < CG_LOST_RING ? m->lost_total : CG_LOST_RING;
    if (m->has_lost_spill && m->lost_spill_max_ns >= lo) return 1;
    for (uint64_t i = 0; i < n; ++i) {
        if (m->lost_ring[i] >= lo && m->lost_ring[i] <= hi) return 1;
    }
    return 0;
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

/* Is there an open window (or a reference about to open one) within the member's tolerance of t?
 * pending[] is sorted by t_ref, so one binary search answers it. */
static int needed(const cg_align_group_t *g, const cg_align_member_t *m, uint64_t t,
                  const uint64_t *extra_refs, uint32_t n_extra)
{
    const uint64_t lo = sat_sub(t, m->tolerance_ns);
    const uint64_t hi = sat_add(t, m->tolerance_ns);
    uint32_t a = 0, b = g->pending_count;
    while (a < b) {
        const uint32_t mid = a + (b - a) / 2u;
        if (g->pending[mid].t_ref_ns < lo) a = mid + 1u;
        else b = mid;
    }
    if (a < g->pending_count && g->pending[a].t_ref_ns <= hi) return 1;
    for (uint32_t i = 0; i < n_extra; ++i) {
        if (extra_refs[i] >= lo && extra_refs[i] <= hi) return 1;
    }
    return 0;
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

static void insert_sample(cg_align_group_t *g, cg_align_member_t *m, const cg_sample_t *s, uint64_t now,
                          cg_emitter_t *em, const uint64_t *refs, uint32_t n_refs)
{
    uint32_t pos;
    if (m->count >= CG_SOURCE_BUFFER_CAPACITY) {
        uint32_t victim = CG_SOURCE_BUFFER_CAPACITY;
        if (g->reclaim_on_full) {
            for (uint32_t i = 0; i < m->count; ++i) {
                if (reclaimable(g, m, &m->samples[i], now, refs, n_refs)) { victim = i; break; }
            }
        }
        if (victim < CG_SOURCE_BUFFER_CAPACITY) {
            const cg_sample_t *v = &m->samples[victim];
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
        } else {
            /* drop_oldest, or (defensive) nothing reclaimable although admission said it fits */
            victim = 0;
            emit_overflow(g, m->source_id, m->samples[0].t_ns, em);
        }
        mark_lost(m, m->samples[victim].t_ns);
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
        /* tie -> earlier sample */
        if (best == NULL || absdiff(prev->t_ns, t) <= absdiff(best->t_ns, t)) best = prev;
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
    for (uint32_t i = 0; i < g->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        const cg_sample_t *best = NULL;
        const int found = nearest(m, w->t_ref_ns, &best);
        const uint64_t win_end = sat_add(w->t_ref_ns, m->tolerance_ns);
        const uint64_t d = found ? absdiff(best->t_ns, w->t_ref_ns) : 0u;

        if (lost_in_span(m, sat_sub(w->t_ref_ns, m->tolerance_ns), win_end)) rec.pressure = 1u;
        if (found && d <= m->tolerance_ns) {
            const uint64_t lo = sat_sub(best->t_ns, best->unc_ns);
            const uint64_t hi = sat_add(best->t_ns, best->unc_ns);
            if (best->t_ns < t_min) t_min = best->t_ns;
            if (best->t_ns > t_max) t_max = best->t_ns;
            if (lo > lo_max) lo_max = lo;
            if (hi < hi_min) hi_min = hi;
            extremes_add(&ext, (int)i + 1, lo, hi);
            rec.matched++;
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

static void apply_retention(cg_align_group_t *g)
{
    for (uint32_t i = 0; i < g->member_count; ++i) {
        cg_align_member_t *m = &g->members[i];
        /* Only the closed reference horizon excludes ALL future admissible
         * references. Pending[0] is not a watermark: an earlier reference may arrive. */
        const uint64_t safe_cut = g->has_closed ? sat_sub(g->last_closed_ref_ns, m->tolerance_ns) : 0u;
        uint64_t cut = safe_cut;
        uint32_t n;
        if (m->has_latest && m->latest_ns > m->retention_ns) {
            const uint64_t r = m->latest_ns - m->retention_ns;
            if (r > cut) cut = r;
        }
        /* Retention and pressure reclamation share the same protection rule.
         * Compact once: protected samples can be interleaved with expired ones. */
        n = 0;
        for (uint32_t j = 0; j < m->count; ++j) {
            if (m->samples[j].t_ns < cut &&
                !needed(g, m, m->samples[j].t_ns, NULL, 0u)) {
                /* A later, admissible reference might need a sample expired
                 * by retention. Preserve bounded evidence of that loss. */
                if (m->samples[j].t_ns >= safe_cut) mark_lost(m, m->samples[j].t_ns);
                continue;
            }
            m->samples[n++] = m->samples[j];
        }
        m->count = n;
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
    g->pending_count++;
}

void cg_align_add_member_reserved(cg_align_group_t *g, int member_index, const cg_sample_t *s, uint64_t now,
                         cg_emitter_t *em, const uint64_t *refs, uint32_t n_refs)
{
    cg_align_member_t *m;
    int late = 0;
    cg_event_t ev;

    if (member_index < 0 || (uint32_t)member_index >= g->member_count) return;
    m = &g->members[member_index];

    if (m->has_closed_horizon && s->t_ns <= m->closed_horizon_ns) {
        late = 1;
    } else if (m->has_latest && m->latest_ns > m->retention_ns && s->t_ns < m->latest_ns - m->retention_ns) {
        late = 1;
    }
    if (late) {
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
        /* The reference may occur later in the admitted batch. Use the same
         * reservation rule as pressure reclamation, not just pending windows. */
        if (!needed(g, m, s->t_ns, refs, n_refs)) return;
    }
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
        forget_lost(m);
    } else {
        g->has_closed = 0;
        g->last_closed_ref_ns = 0;
    }
}
