#include "cg_core.h"

#include <string.h>

static void sync_stats(cg_core_t *c)
{
    c->stats.events_total = c->emitter.events;
    c->stats.anomalies_total = c->emitter.anomalies;
    c->stats.window_records = c->emitter.windows;
    c->stats.windows_closed = 0;
    c->stats.samples_evicted = 0;
    memset(c->stats.windows_by_status, 0, sizeof(c->stats.windows_by_status));
    memset(c->stats.windows_by_reason, 0, sizeof(c->stats.windows_by_reason));
    memset(c->stats.windows_by_evidence, 0, sizeof(c->stats.windows_by_evidence));
    memset(c->stats.windows_by_verdict, 0, sizeof(c->stats.windows_by_verdict));
    memset(c->stats.samples_lost, 0, sizeof(c->stats.samples_lost));
    c->stats.ledger_merges = 0;
    c->stats.ref_contract_violations = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) {
        const cg_align_group_t *grp = &c->groups[g];
        c->stats.windows_closed += grp->windows_closed;
        c->stats.samples_evicted += grp->samples_evicted;
        for (uint32_t k = 0; k < (uint32_t)CG_WSTATUS_COUNT; ++k) c->stats.windows_by_status[k] += grp->by_status[k];
        for (uint32_t k = 0; k < (uint32_t)CG_CLOSE_COUNT; ++k) c->stats.windows_by_reason[k] += grp->by_reason[k];
        for (uint32_t k = 0; k < (uint32_t)CG_EVIDENCE_COUNT; ++k) c->stats.windows_by_evidence[k] += grp->by_evidence[k];
        for (uint32_t k = 0; k < (uint32_t)CG_VERDICT_COUNT; ++k) c->stats.windows_by_verdict[k] += grp->by_verdict[k];
        for (uint32_t k = 0; k < CG_LOSS_REASONS; ++k) c->stats.samples_lost[k] += grp->samples_lost[k];
        c->stats.ledger_merges += grp->ledger_merges;
        c->stats.ref_contract_violations += grp->ref_contract_violations;
    }
}

void cg_core_set_window_sink(cg_core_t *c, cg_window_sink_fn sink, void *ctx)
{
    c->emitter.wfn = sink;
    c->emitter.wctx = ctx;
}

int cg_core_init(cg_core_t *c, const cg_config_t *cfg, cg_event_sink_fn sink, void *sink_ctx)
{
    char err[16];
    if (c == NULL || cfg == NULL) return -1;
    if (cg_config_validate(cfg, err, sizeof(err)) != 0) return -1;
    memset(c, 0, sizeof(*c));
    c->cfg = *cfg;
    c->emitter.fn = sink;
    c->emitter.ctx = sink_ctx;

    c->group_count = c->cfg.group_count;
    for (uint32_t g = 0; g < c->group_count; ++g) {
        cg_align_init(&c->groups[g], &c->cfg.groups[g], &c->cfg);
    }
    c->source_count = c->cfg.source_count;
    for (uint32_t i = 0; i < c->source_count; ++i) {
        cg_source_state_t *s = &c->sources[i];
        s->cfg = &c->cfg.sources[i];
        s->group_index = -1;
        s->member_index = -1;
        for (uint32_t g = 0; g < c->group_count; ++g) {
            if (c->groups[g].reference_source == s->cfg->id) {
                s->group_index = (int)g;
            } else {
                const int mi = cg_align_member_index(&c->groups[g], s->cfg->id);
                if (mi >= 0) { s->group_index = (int)g; s->member_index = mi; }
            }
        }
        if (cg_seq_tracker_init(&s->seq, s->cfg->sequence_bits, s->cfg->reorder_window) != 0) return -1;
    }
    return 0;
}

void cg_core_begin_session(cg_core_t *c, uint64_t session_id, uint64_t now_ns)
{
    c->emitter.session_id = session_id;
    c->emitter.batch_id = 0;
    c->session_start_ns = now_ns;
    for (uint32_t i = 0; i < c->source_count; ++i) {
        cg_source_state_t *s = &c->sources[i];
        (void)cg_seq_tracker_init(&s->seq, s->cfg->sequence_bits, s->cfg->reorder_window);
        s->has_arrival = 0;
        s->last_arrival_ns = 0;
        s->life = CG_SRC_NEVER_SEEN;
        s->never_seen_reported = 0;
        s->clock_state = CG_CLOCKSTATE_NONE;
        s->gap_confirm_accum = 0;
        s->age_floor_ns = 0;
        s->age_learned = 0;
    }
    for (uint32_t g = 0; g < c->group_count; ++g) cg_align_reset_runtime(&c->groups[g]);
    c->session_base_closed = 0;
    c->session_base_timed_out = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) {
        c->session_base_closed += c->groups[g].windows_closed;
        c->session_base_timed_out += c->groups[g].windows_timed_out;
    }
}

static cg_source_state_t *find_source(cg_core_t *c, uint32_t id)
{
    for (uint32_t i = 0; i < c->source_count; ++i) {
        if (c->sources[i].cfg->id == id) return &c->sources[i];
    }
    return NULL;
}

uint32_t cg_core_queue_depth(const cg_core_t *c)
{
    uint32_t d = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) d += cg_align_depth(&c->groups[g]);
    return d;
}

uint32_t cg_core_queue_capacity(const cg_core_t *c)
{
    uint32_t d = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) d += cg_align_capacity(&c->groups[g]);
    return d;
}

uint32_t cg_core_pending_windows(const cg_core_t *c)
{
    uint32_t d = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) d += c->groups[g].pending_count;
    return d;
}

uint32_t cg_core_pending_capacity(const cg_core_t *c)
{
    return c->group_count * CG_MAX_PENDING_WINDOWS;
}

static void fill_frame_event(cg_event_t *ev, cg_event_type_t type, const cg_frame_wire_t *f, uint64_t arrival)
{
    cg_event_init(ev, type);
    ev->source_id = f->source_id;
    ev->clock_domain_id = f->clock_domain_id;
    ev->boot_id = f->source_boot_id;
    ev->sequence = f->sequence;
    ev->capture_raw = f->capture_timestamp_raw;
    ev->arrival_ns = arrival;
}

static void emit_simple(cg_core_t *c, cg_event_type_t type, const cg_frame_wire_t *f, uint64_t arrival, uint64_t value)
{
    cg_event_t ev;
    fill_frame_event(&ev, type, f, arrival);
    ev.value = value;
    cg_emit(&c->emitter, &ev);
}

static int source_index(const cg_core_t *c, uint32_t id)
{
    for (uint32_t i = 0; i < c->source_count; ++i) {
        if (c->sources[i].cfg->id == id) return (int)i;
    }
    return -1;
}

/* Would this frame reach the alignment engine? Pure: no state is changed (sequence tracking runs on
 * a copy). *t_out receives the mapped capture time. Restarts are conservative: the purge they cause
 * is not credited. */
static int frame_aligned_time(const cg_core_t *c, const cg_source_state_t *src, cg_seq_tracker_t *trk,
                              const cg_frame_wire_t *f, uint64_t arrival, uint64_t *t_out)
{
    const cg_clock_domain_t *dom;
    cg_seq_update_t up;
    uint64_t t = 0;
    uint32_t unc = 0;
    if (src->group_index < 0 || f->clock_domain_id != src->cfg->domain_id) return 0;
    up = cg_seq_tracker_update(trk, f->source_boot_id, f->sequence); /* on a copy */
    switch (up.outcome) {
    case CG_SEQT_FIRST:
    case CG_SEQT_IN_ORDER:
    case CG_SEQT_GAP:
    case CG_SEQT_REORDERED:
    case CG_SEQT_RESTART:
        break;
    default:
        return 0;           /* duplicate, stale, ambiguous, old epoch, out of range */
    }
    dom = cg_config_find_domain(&c->cfg, f->clock_domain_id);
    if (cg_clock_map(dom, f->capture_timestamp_raw, f->timestamp_uncertainty_ns, c->cfg.max_mapping_uncertainty_ns,
                     &t, &unc) != CG_MAP_OK) {
        return 0;
    }
    if (t > arrival && t - arrival > unc) return 0; /* future timestamp: not aligned */
    *t_out = t;
    return 1;
}

/* Admission plan (audit P1-05, V3.3 N32-01). Built for EVERY overflow policy, because commit uses
 * it as the set of references the batch will open:
 *   1. references: only those that will open a window (not late, not already open, not repeated in
 *      the batch) are planned; a late reference reserves nothing;
 *   2. members: a frame needs a slot iff cg_align_would_store() - the same lifecycle rule commit
 *      applies - says it will be stored, given the planned references;
 *   3. room = free slots + samples the rule would give up + (adaptive) reclaimable samples.
 * Returns 1 if everything fits. drop_oldest never refuses; the caller ignores the result then. */
static int batch_fits(const cg_core_t *c, const cg_frame_wire_t *frames, uint32_t count, uint64_t arrival,
                      uint64_t refs[CG_MAX_GROUPS][CG_MAX_BATCH], uint32_t need_ref[CG_MAX_GROUPS])
{
    cg_seq_tracker_t trk[CG_MAX_SOURCES];
    uint32_t need[CG_MAX_GROUPS][CG_MAX_GROUP_MEMBERS];
    uint64_t ft[CG_MAX_BATCH];
    int fsrc[CG_MAX_BATCH];
    int fits = 1;
    memset(need, 0, sizeof(need));
    memset(need_ref, 0, sizeof(uint32_t) * CG_MAX_GROUPS);
    if (count > CG_MAX_BATCH) return 0; /* the dispatcher never passes more */
    for (uint32_t i = 0; i < c->source_count; ++i) trk[i] = c->sources[i].seq;
    for (uint32_t i = 0; i < count; ++i) {
        const int idx = source_index(c, frames[i].source_id);
        const cg_source_state_t *src;
        uint64_t t = 0;
        fsrc[i] = -1;
        ft[i] = 0;
        if (idx < 0) continue;
        src = &c->sources[idx];
        if (!frame_aligned_time(c, src, &trk[idx], &frames[i], arrival, &t)) continue;
        fsrc[i] = idx;
        ft[i] = t;
        if (src->member_index < 0) {
            const uint32_t g = (uint32_t)src->group_index;
            int dup = 0;
            if (!cg_align_opens_window(&c->groups[g], t)) continue;
            for (uint32_t k = 0; k < need_ref[g]; ++k) dup |= refs[g][k] == t;
            if (!dup) refs[g][need_ref[g]++] = t;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        const cg_source_state_t *src;
        if (fsrc[i] < 0) continue;
        src = &c->sources[fsrc[i]];
        if (src->member_index < 0) continue;
        if (cg_align_would_store(&c->groups[src->group_index], src->member_index, ft[i],
                                 refs[src->group_index], need_ref[src->group_index]))
            need[src->group_index][src->member_index]++;
    }
    for (uint32_t g = 0; g < c->group_count && fits; ++g) {
        if (need_ref[g] > cg_align_pending_free(&c->groups[g])) fits = 0;
        for (uint32_t m = 0; m < c->groups[g].member_count && fits; ++m) {
            if (need[g][m] == 0u) continue;
            if (need[g][m] > cg_align_room(&c->groups[g], (int)m, arrival, refs[g], need_ref[g])) fits = 0;
        }
    }
    return fits;
}

static void reject(cg_core_t *c, cg_event_type_t type, const cg_frame_wire_t *f, uint64_t arrival,
                   uint64_t value, cg_ingest_result_t *res)
{
    emit_simple(c, type, f, arrival, value);
    res->rejected++;
    c->stats.frames_rejected++;
}

/* age_ns > limit, where age may be negative */
static int age_above(int64_t age, uint64_t limit)
{
    return age > 0 && (uint64_t)age > limit;
}

/* Age consistency (docs/age_check.md), on when the source has age_band > 0. age = arrival - capture is
 * the transport latency minus the stamp's error. The first age_learn mapped frames of a session learn
 * the floor of the age; the floor is then frozen. If the latency of every frame lies within age_band of
 * its minimum and the stamps were right while learning, a frame's stamp has moved by at most
 * |age - floor| + age_band since then, whether its clock drifted or its transport changed: the two cannot
 * be told apart here, so the stamp's uncertainty grows by that much and the interval verdict decides.
 * Returns the frame's uncertainty, unchanged while learning or when the check is off. */
static uint32_t age_consistency(cg_source_state_t *src, int64_t age, uint32_t unc, uint32_t *band_out,
                                int64_t *dev_out)
{
    const uint32_t learn = src->cfg->age_learn != 0u ? src->cfg->age_learn : CG_AGE_LEARN_DEFAULT;
    uint64_t dev;
    uint64_t wide;

    *band_out = 0;
    *dev_out = 0;
    if (src->cfg->age_band_ns == 0u || age == CG_AGE_UNKNOWN) return unc;
    if (src->age_learned < learn) {
        if (src->age_learned == 0u || age < src->age_floor_ns) src->age_floor_ns = age;
        src->age_learned++;
        return unc;
    }
    /* both are >= -UINT32_MAX and <= INT64_MAX: the difference fits in uint64_t */
    dev = age >= src->age_floor_ns ? (uint64_t)age - (uint64_t)src->age_floor_ns
                                   : (uint64_t)src->age_floor_ns - (uint64_t)age;
    wide = (uint64_t)unc;
    wide = dev > UINT32_MAX - wide ? UINT32_MAX : wide + dev;
    wide = src->cfg->age_band_ns > UINT32_MAX - wide ? UINT32_MAX : wide + src->cfg->age_band_ns;
    /* the signed deviation, for member selection (cg_alignment.c age_gap) */
    *band_out = src->cfg->age_band_ns > UINT32_MAX ? UINT32_MAX : (uint32_t)src->cfg->age_band_ns;
    *dev_out = dev > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)dev;
    if (age < src->age_floor_ns) *dev_out = -*dev_out;
    return (uint32_t)wide;
}

static void process_frame(cg_core_t *c, const cg_frame_wire_t *f, uint64_t arrival, cg_ingest_result_t *res,
                          uint64_t refs[CG_MAX_GROUPS][CG_MAX_BATCH], const uint32_t need_ref[CG_MAX_GROUPS])
{
    cg_source_state_t *src = find_source(c, f->source_id);
    const cg_clock_domain_t *dom;
    cg_seq_update_t up;
    cg_map_status_t ms;
    uint64_t capture_ns = 0;
    uint32_t unc = 0;
    uint32_t decl_unc = 0;   /* age check (age_consistency): the uncertainty before it, its band, a = age - floor */
    uint32_t age_band = 0;
    int64_t age_dev = 0;
    int usable = 1;
    int map_valid = 0;
    int64_t age = CG_AGE_UNKNOWN;
    cg_event_t ev;
    cg_clock_state_t clock_before;

    c->stats.frames_received++;
    if (src == NULL) {
        reject(c, CG_EV_UNKNOWN_SOURCE, f, arrival, 0u, res);
        return;
    }
    /* P1-02: a source has exactly one clock domain; check before touching any state */
    if (f->clock_domain_id != src->cfg->domain_id) {
        reject(c, CG_EV_CLOCK_DOMAIN_MISMATCH, f, arrival, src->cfg->domain_id, res);
        return;
    }
    up = cg_seq_tracker_update(&src->seq, f->source_boot_id, f->sequence);
    if (up.outcome == CG_SEQT_OUT_OF_RANGE) {
        reject(c, CG_EV_INVALID_FRAME, f, arrival, 0u, res);
        return;
    }
    if (up.outcome == CG_SEQT_STALE_EPOCH) {
        reject(c, CG_EV_STALE_EPOCH, f, arrival, src->seq.boot_id, res);
        return;
    }
    res->accepted++;
    c->stats.frames_accepted++;
    src->frames++;

    /* P1-01 lifecycle */
    if (src->life == CG_SRC_SILENT || (src->life == CG_SRC_NEVER_SEEN && src->never_seen_reported)) {
        const uint64_t since = src->has_arrival ? src->last_arrival_ns : c->session_start_ns;
        emit_simple(c, CG_EV_SOURCE_RECOVERED, f, arrival, arrival > since ? arrival - since : 0u);
    }
    src->life = CG_SRC_ACTIVE;
    src->has_arrival = 1;
    src->last_arrival_ns = arrival;

    /* clock mapping */
    clock_before = src->clock_state;
    dom = cg_config_find_domain(&c->cfg, f->clock_domain_id);
    ms = cg_clock_map(dom, f->capture_timestamp_raw, f->timestamp_uncertainty_ns,
                      c->cfg.max_mapping_uncertainty_ns, &capture_ns, &unc);
    if (ms == CG_MAP_OK) {
        map_valid = 1;
        src->clock_state = CG_CLOCKSTATE_OK;
    } else if (ms == CG_MAP_UNCERTAIN) {
        if (src->clock_state != CG_CLOCKSTATE_UNCERTAIN) emit_simple(c, CG_EV_CLOCK_MAPPING_UNCERTAIN, f, arrival, unc);
        src->clock_state = CG_CLOCKSTATE_UNCERTAIN;
    } else {
        if (src->clock_state != CG_CLOCKSTATE_UNKNOWN) emit_simple(c, CG_EV_CLOCK_DOMAIN_UNKNOWN, f, arrival, 0u);
        src->clock_state = CG_CLOCKSTATE_UNKNOWN;
    }

    if (map_valid) {
        if (capture_ns > arrival) {
            const uint64_t ahead = capture_ns - arrival;
            if (ahead > unc) {
                usable = 0; /* timestamp from the future: do not align on it */
                fill_frame_event(&ev, CG_EV_FUTURE_TIMESTAMP, f, arrival);
                ev.capture_ns = capture_ns;
                ev.map_valid = 1;
                ev.uncertainty_ns = unc;
                ev.value = ahead;
                cg_emit(&c->emitter, &ev);
            } else {
                age = -(int64_t)ahead; /* within uncertainty */
            }
        } else if (arrival - capture_ns <= (uint64_t)INT64_MAX) {
            age = (int64_t)(arrival - capture_ns);
        }
    }
    /* the future check above uses the declared uncertainty only; the age check widens it afterwards */
    if (map_valid && usable) {
        decl_unc = unc;
        unc = age_consistency(src, age, unc, &age_band, &age_dev);
        if (c->cfg.max_mapping_uncertainty_ns != 0u && unc > c->cfg.max_mapping_uncertainty_ns) {
            /* the stamp is no longer known well enough to align on: the same rule as a mapping whose
             * declared uncertainty is over the limit (CG_MAP_UNCERTAIN) */
            map_valid = 0;
            age = CG_AGE_UNKNOWN;
            if (clock_before != CG_CLOCKSTATE_UNCERTAIN) emit_simple(c, CG_EV_CLOCK_MAPPING_UNCERTAIN, f, arrival, unc);
            src->clock_state = CG_CLOCKSTATE_UNCERTAIN;
        }
    }

    fill_frame_event(&ev, CG_EV_ACCEPT, f, arrival);
    ev.capture_ns = map_valid ? capture_ns : 0u;
    ev.map_valid = (uint32_t)map_valid;
    ev.uncertainty_ns = unc;
    ev.age_ns = age;
    cg_emit(&c->emitter, &ev);

    switch (up.outcome) {
    case CG_SEQT_RESTART:
        emit_simple(c, CG_EV_SOURCE_RESTART, f, arrival, 0u); /* old-session gaps follow as GAP_CONFIRMED */
        if (src->group_index >= 0) {
            /* P1-04: new epoch - never compare it with samples or windows of the old one */
            cg_align_source_restart(&c->groups[src->group_index], src->member_index, arrival, &c->emitter);
        }
        break;
    case CG_SEQT_GAP:
        emit_simple(c, CG_EV_GAP_PENDING, f, arrival, up.missing);
        break;
    case CG_SEQT_DUPLICATE:
        emit_simple(c, CG_EV_DUPLICATE, f, arrival, 0u);
        usable = 0;
        break;
    case CG_SEQT_REORDERED:
        emit_simple(c, CG_EV_REORDERED, f, arrival, 0u);
        break;
    case CG_SEQT_STALE:
        emit_simple(c, CG_EV_STALE_SEQUENCE, f, arrival, 0u);
        usable = 0;
        break;
    case CG_SEQT_AMBIGUOUS:
        emit_simple(c, CG_EV_SEQ_AMBIGUOUS, f, arrival, 0u);
        usable = 0;
        break;
    default:
        break;
    }
    /* A gap leaves the reorder window one number per frame; report the whole run once. */
    if (up.outcome == CG_SEQT_RESTART) {
        const uint64_t total = src->gap_confirm_accum + up.confirmed;
        src->gap_confirm_accum = 0;
        if (total > 0u) emit_simple(c, CG_EV_GAP_CONFIRMED, f, arrival, total);
    } else if (up.confirmed > 0u) {
        src->gap_confirm_accum += up.confirmed;
    } else if (src->gap_confirm_accum > 0u) {
        emit_simple(c, CG_EV_GAP_CONFIRMED, f, arrival, src->gap_confirm_accum);
        src->gap_confirm_accum = 0;
    }

    /* P1-03: age against max_age with its uncertainty interval [age - unc, age + unc] */
    if (map_valid && age != CG_AGE_UNKNOWN && src->cfg->max_age_ns > 0u) {
        const int64_t lower = age - (int64_t)unc;
        const int64_t upper = age > INT64_MAX - (int64_t)unc ? INT64_MAX : age + (int64_t)unc;
        cg_event_type_t type = CG_EV_COUNT;
        if (age_above(lower, src->cfg->max_age_ns)) type = CG_EV_AGE_EXCEEDED;
        else if (age_above(upper, src->cfg->max_age_ns)) type = CG_EV_AGE_UNCERTAIN;
        if (type != CG_EV_COUNT) {
            fill_frame_event(&ev, type, f, arrival);
            ev.capture_ns = capture_ns;
            ev.map_valid = 1;
            ev.age_ns = age;
            ev.uncertainty_ns = unc;
            ev.value = age > 0 ? (uint64_t)age : 0u;
            cg_emit(&c->emitter, &ev);
        }
    }

    if (usable && map_valid && src->group_index >= 0) {
        cg_sample_t s;
        s.t_ns = capture_ns;
        s.sequence = f->sequence;
        s.boot_id = f->source_boot_id;
        s.arrival_ns = arrival;
        s.unc_ns = unc;
        s.age_band_ns = age_band;
        s.age_dev_ns = age_dev;
        s.decl_unc_ns = decl_unc;
        if (src->member_index < 0) {
            cg_align_add_reference(&c->groups[src->group_index], &s, &c->emitter);
        } else {
            cg_align_add_member_reserved(&c->groups[src->group_index], src->member_index, &s, arrival, &c->emitter,
                                         refs[src->group_index], need_ref[src->group_index]);
        }
    }
}

void cg_core_ingest(cg_core_t *c, const cg_frame_wire_t *frames, uint32_t count,
                    uint64_t arrival_ns, uint64_t batch_id, cg_ingest_result_t *res)
{
    uint64_t refs[CG_MAX_GROUPS][CG_MAX_BATCH];
    uint32_t need_ref[CG_MAX_GROUPS] = {0};
    memset(res, 0, sizeof(*res));
    /* Time advances independently of admission, including on BUSY. A refused
     * batch cannot change sequence/frame state, but overdue windows must close. */
    c->emitter.batch_id = 0;
    for (uint32_t g = 0; g < c->group_count; ++g)
        cg_align_expire(&c->groups[g], arrival_ns, &c->emitter);
    c->emitter.batch_id = batch_id;
    c->stats.batches++;

    if (!batch_fits(c, frames, count, arrival_ns, refs, need_ref) &&
        c->cfg.overflow_policy != CG_OVERFLOW_DROP_OLDEST) {
        cg_event_t ev;
        cg_event_init(&ev, CG_EV_BACKPRESSURE);
        ev.arrival_ns = arrival_ns;
        ev.value = count;
        cg_emit(&c->emitter, &ev);
        c->stats.busy_batches++;
        res->status = CG_STATUS_BUSY;
    } else {
        res->status = CG_STATUS_OK;
        for (uint32_t i = 0; i < count; ++i) process_frame(c, &frames[i], arrival_ns, res, refs, need_ref);
        for (uint32_t g = 0; g < c->group_count; ++g) {
            (void)cg_align_poll(&c->groups[g], arrival_ns, CG_ALIGN_POLL, &c->emitter);
        }
    }
    res->queue_depth = cg_core_queue_depth(c);
    res->queue_capacity = cg_core_queue_capacity(c);
    res->pending_windows = cg_core_pending_windows(c);
    res->pending_capacity = cg_core_pending_capacity(c);
    sync_stats(c);
}

void cg_core_tick(cg_core_t *c, uint64_t now_ns)
{
    c->emitter.batch_id = 0;
    for (uint32_t i = 0; i < c->source_count; ++i) {
        cg_source_state_t *s = &c->sources[i];
        cg_event_t ev;
        if (s->life == CG_SRC_NEVER_SEEN && !s->never_seen_reported) {
            const uint64_t limit = cg_source_first_arrival_timeout(s->cfg);
            if (limit > 0u && now_ns >= c->session_start_ns && now_ns - c->session_start_ns >= limit) {
                cg_event_init(&ev, CG_EV_SOURCE_NEVER_SEEN);
                ev.source_id = s->cfg->id;
                ev.arrival_ns = now_ns;
                ev.value = now_ns - c->session_start_ns;
                cg_emit(&c->emitter, &ev);
                s->never_seen_reported = 1;
            }
        } else if (s->life == CG_SRC_ACTIVE) {
            const uint64_t limit = s->cfg->silence_timeout_ns;
            if (limit > 0u && now_ns >= s->last_arrival_ns && now_ns - s->last_arrival_ns >= limit) {
                cg_event_init(&ev, CG_EV_SOURCE_SILENT);
                ev.source_id = s->cfg->id;
                ev.arrival_ns = now_ns;
                ev.value = now_ns - s->last_arrival_ns;
                cg_emit(&c->emitter, &ev);
                s->life = CG_SRC_SILENT;
            }
        }
    }
    for (uint32_t g = 0; g < c->group_count; ++g) (void)cg_align_poll(&c->groups[g], now_ns, CG_ALIGN_POLL, &c->emitter);
    sync_stats(c);
}

static void flush_with(cg_core_t *c, uint64_t now_ns, cg_align_force_t force, cg_flush_result_t *res)
{
    const uint64_t before = c->emitter.events;
    uint64_t closed = 0, timed_out = 0;
    memset(res, 0, sizeof(*res));
    c->emitter.batch_id = 0;
    for (uint32_t g = 0; g < c->group_count; ++g) {
        (void)cg_align_poll(&c->groups[g], now_ns, force, &c->emitter);
        closed += c->groups[g].windows_closed;
        timed_out += c->groups[g].windows_timed_out;
    }
    closed -= c->session_base_closed;
    timed_out -= c->session_base_timed_out;
    res->windows_closed = closed > UINT32_MAX ? UINT32_MAX : (uint32_t)closed;
    res->windows_timed_out = timed_out > UINT32_MAX ? UINT32_MAX : (uint32_t)timed_out;
    for (uint32_t i = 0; i < c->source_count; ++i) {
        cg_source_state_t *s = &c->sources[i];
        const uint64_t confirmed = s->gap_confirm_accum + cg_seq_tracker_confirm_all(&s->seq);
        s->gap_confirm_accum = 0;
        if (confirmed > 0u) {
            cg_event_t ev;
            cg_event_init(&ev, CG_EV_GAP_CONFIRMED);
            ev.source_id = s->cfg->id;
            ev.boot_id = s->seq.boot_id;
            ev.sequence = s->seq.high_water;
            ev.arrival_ns = now_ns;
            ev.value = confirmed;
            cg_emit(&c->emitter, &ev);
        }
    }
    /* end of the data: no silence / never-seen reports until a source sends again */
    for (uint32_t i = 0; i < c->source_count; ++i) c->sources[i].life = CG_SRC_DRAINED;
    res->events_emitted = (uint32_t)(c->emitter.events - before);
    sync_stats(c);
}

void cg_core_flush(cg_core_t *c, uint64_t now_ns, cg_flush_result_t *res)
{
    flush_with(c, now_ns, CG_ALIGN_FORCE_FLUSH, res);
}

void cg_core_end_session(cg_core_t *c, uint64_t now_ns, int unclean)
{
    cg_flush_result_t fr;
    if (unclean) {
        cg_event_t ev;
        cg_event_init(&ev, CG_EV_CLIENT_DISCONNECTED);
        ev.arrival_ns = now_ns;
        c->emitter.batch_id = 0;
        cg_emit(&c->emitter, &ev);
    }
    flush_with(c, now_ns, unclean ? CG_ALIGN_FORCE_DISCONNECT : CG_ALIGN_FORCE_FLUSH, &fr);
}
