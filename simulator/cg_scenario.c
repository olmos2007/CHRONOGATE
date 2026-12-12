/* Synthetic sensor streams with reproducible fault injection (seeded xorshift64*). */
#include "cg_scenario.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg_time.h"

#define DUPLICATE_GAP_NS 100000u /* duplicate copy follows the original by 100 us */
#define REORDER_GAP_NS   1000u   /* reordered frame is sent 1 us after its successor */

static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * UINT64_C(2685821657736338717);
}

static uint64_t period_ns(const cg_source_config_t *s)
{
    double p = 1e9 / s->rate_hz + 0.5;
    if (p < 1.0) p = 1.0;
    return (uint64_t)p;
}

static uint64_t frames_for(const cg_config_t *cfg, const cg_source_config_t *s)
{
    const uint64_t p = period_ns(s);
    if (s->phase_ns >= cfg->duration_ns) return 0;
    return (cfg->duration_ns - s->phase_ns + p - 1u) / p;
}

size_t cg_scenario_capacity_needed(const cg_config_t *cfg)
{
    size_t n = 0;
    for (uint32_t i = 0; i < cfg->source_count; ++i) n += (size_t)frames_for(cfg, &cfg->sources[i]);
    return n + cfg->fault_count + 1u; /* duplicates add at most one frame each */
}

static int cmp_frames(const void *a, const void *b)
{
    const cg_scenario_frame_t *x = (const cg_scenario_frame_t *)a;
    const cg_scenario_frame_t *y = (const cg_scenario_frame_t *)b;
    if (x->send_offset_ns != y->send_offset_ns) return x->send_offset_ns < y->send_offset_ns ? -1 : 1;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    return 0;
}

void cg_scenario_sort(cg_scenario_frame_t *frames, size_t count)
{
    qsort(frames, count, sizeof(frames[0]), cmp_frames);
}

static uint64_t mask_for(uint32_t bits)
{
    return bits >= 64u ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
}

int cg_scenario_generate(const cg_config_t *cfg, cg_scenario_frame_t *out, size_t cap, size_t *count)
{
    size_t n = 0;
    uint64_t rng = cfg->seed != 0u ? cfg->seed : UINT64_C(0x9E3779B97F4A7C15);
    uint64_t order = 0;

    if (cfg->source_count == 0u || out == NULL || count == NULL) return -1;
    if (cap < cg_scenario_capacity_needed(cfg)) return -1;

    for (uint32_t si = 0; si < cfg->source_count; ++si) {
        const cg_source_config_t *s = &cfg->sources[si];
        const uint64_t p = period_ns(s);
        const uint64_t total = frames_for(cfg, s);
        const uint64_t mask = mask_for(s->sequence_bits);

        for (uint64_t k = 0; k < total; ++k) {
            cg_scenario_frame_t f;
            uint64_t latency = s->latency_ns;
            int dropped = 0;
            int64_t reorder_partner = -1;

            memset(&f, 0, sizeof(f));
            f.source_id = s->id;
            f.capture_offset_ns = (int64_t)(s->phase_ns + k * p);
            f.boot_id = s->boot_id;
            f.sequence = (s->start_seq + k) & mask;
            f.uncertainty_ns = s->timestamp_uncertainty_ns;
            f.fault = CG_SCENARIO_NO_FAULT;

            if (s->jitter_ns > 0u) {
                const uint64_t span = 2u * s->jitter_ns + 1u;
                const int64_t j = (int64_t)(rng_next(&rng) % span) - (int64_t)s->jitter_ns;
                latency = (j < 0 && (uint64_t)(-j) > latency) ? 0u : (uint64_t)((int64_t)latency + j);
            }
            f.send_offset_ns = (uint64_t)f.capture_offset_ns + latency;

            for (uint32_t fi = 0; fi < cfg->fault_count; ++fi) {
                const cg_fault_config_t *fc = &cfg->faults[fi];
                const int in_range = k >= fc->at && k < fc->at + fc->count;
                if (fc->source_id != s->id) continue;
                switch (fc->kind) {
                case CG_FAULT_DROP:
                    if (in_range) dropped = 1;
                    if (k == fc->at + fc->count) { f.fault = (int32_t)fc->kind; f.fault_id = fc->id; }
                    break;
                case CG_FAULT_RESTART:
                    if (k >= fc->at) {
                        f.boot_id = fc->new_boot_id;
                        f.sequence = (fc->restart_seq + (k - fc->at)) & mask;
                        if (k == fc->at) { f.fault = (int32_t)fc->kind; f.fault_id = fc->id; }
                    }
                    break;
                case CG_FAULT_SKEW:
                    if (in_range) {
                        f.capture_offset_ns += fc->value_ns;
                        f.fault = (int32_t)fc->kind; f.fault_id = fc->id;
                    }
                    break;
                case CG_FAULT_DELAY:
                    if (in_range) {
                        f.send_offset_ns = (fc->value_ns < 0 && (uint64_t)(-fc->value_ns) > f.send_offset_ns)
                                               ? 0u : (uint64_t)((int64_t)f.send_offset_ns + fc->value_ns);
                        f.fault = (int32_t)fc->kind; f.fault_id = fc->id;
                    }
                    break;
                case CG_FAULT_REORDER:
                    if (k == fc->at && k + 1u < total) {
                        reorder_partner = (int64_t)fc->id;
                        f.fault = (int32_t)fc->kind; f.fault_id = fc->id;
                    }
                    break;
                case CG_FAULT_DUPLICATE:
                case CG_FAULT_KIND_COUNT:
                default:
                    break;
                }
            }
            if (dropped) continue;
            if (reorder_partner >= 0) {
                /* send after the next frame's nominal send time */
                f.send_offset_ns = s->phase_ns + (k + 1u) * p + s->latency_ns + s->jitter_ns + REORDER_GAP_NS;
            }
            f.order = order++;
            out[n++] = f;

            for (uint32_t fi = 0; fi < cfg->fault_count; ++fi) {
                const cg_fault_config_t *fc = &cfg->faults[fi];
                if (fc->source_id == s->id && fc->kind == CG_FAULT_DUPLICATE && k == fc->at) {
                    cg_scenario_frame_t d = f;
                    d.send_offset_ns += DUPLICATE_GAP_NS;
                    d.fault = (int32_t)fc->kind;
                    d.fault_id = fc->id;
                    d.order = order++;
                    out[n++] = d;
                }
            }
        }
    }
    cg_scenario_sort(out, n);
    *count = n;
    return 0;
}

int cg_build_wire_frame(const cg_config_t *cfg, const cg_scenario_frame_t *sf, uint64_t capture_common_ns,
                        cg_frame_wire_t *out)
{
    const cg_source_config_t *s = cg_config_find_source(cfg, sf->source_id);
    const cg_clock_domain_t *d;
    uint64_t raw = 0;

    memset(out, 0, sizeof(*out));
    out->source_id = sf->source_id;
    out->source_boot_id = sf->boot_id;
    out->sequence = sf->sequence;
    out->timestamp_uncertainty_ns = sf->uncertainty_ns;
    if (s == NULL) return -1;
    out->clock_domain_id = s->domain_id;
    d = cg_config_find_domain(cfg, s->domain_id);
    if (d == NULL) return -1;
    if (d->kind == CG_CLOCK_UNKNOWN) {
        /* a foreign clock with an arbitrary epoch: the monitor must not compare it */
        raw = (uint64_t)sf->capture_offset_ns + UINT64_C(1000000000000);
    } else if (cg_clock_raw_from_common(d, capture_common_ns, &raw) != 0) {
        return -1;
    }
    out->capture_timestamp_raw = raw;
    return 0;
}

static void verr(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (err == NULL || errlen == 0u) return;
    va_start(ap, fmt);
    (void)vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

int cg_scenario_validate(const cg_config_t *cfg, const cg_scenario_frame_t *frames, size_t count,
                         cg_scenario_bounds_t *bounds, char *err, size_t errlen)
{
    const uint64_t horizon = cfg->max_horizon_ns;
    cg_scenario_bounds_t b;

    b.max_send_offset_ns = 0;
    b.min_capture_offset_ns = INT64_MAX;
    b.max_capture_offset_ns = INT64_MIN;
    if (count == 0u) {
        verr(err, errlen, "scenario is empty");
        return -1;
    }
    if (horizon == 0u || horizon > CG_HORIZON_LIMIT_NS) {
        verr(err, errlen, "scenario horizon %" PRIu64 " ns is invalid", horizon);
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        const cg_scenario_frame_t *f = &frames[i];
        const cg_source_config_t *s = cg_config_find_source(cfg, f->source_id);
        if (s == NULL) {
            verr(err, errlen, "frame %zu: source_id %" PRIu32 " is not in the config", i, f->source_id);
            return -1;
        }
        if (f->send_offset_ns > horizon) {
            verr(err, errlen, "frame %zu (source %" PRIu32 ", sequence %" PRIu64 "): send_offset %" PRIu64
                 " ns is outside the scenario horizon of %" PRIu64 " ns", i, f->source_id, f->sequence,
                 f->send_offset_ns, horizon);
            return -1;
        }
        if (f->capture_offset_ns > (int64_t)horizon || f->capture_offset_ns < -(int64_t)horizon) {
            verr(err, errlen, "frame %zu (source %" PRIu32 ", sequence %" PRIu64 "): capture_offset %" PRId64
                 " ns is outside +/- the scenario horizon of %" PRIu64 " ns", i, f->source_id, f->sequence,
                 f->capture_offset_ns, horizon);
            return -1;
        }
        if (s->sequence_bits < 64u && f->sequence >= (UINT64_C(1) << s->sequence_bits)) {
            verr(err, errlen, "frame %zu: sequence %" PRIu64 " does not fit %" PRIu32 " bits of source %" PRIu32,
                 i, f->sequence, s->sequence_bits, f->source_id);
            return -1;
        }
        if (f->fault < 0) {
            if (f->fault_id != 0u) {
                verr(err, errlen, "frame %zu: fault_id %" PRIu32 " without a fault type", i, f->fault_id);
                return -1;
            }
        } else {
            int found = 0;
            for (uint32_t k = 0; k < cfg->fault_count; ++k) {
                if (cfg->faults[k].id == f->fault_id && (int32_t)cfg->faults[k].kind == f->fault &&
                    cfg->faults[k].source_id == f->source_id) {
                    found = 1;
                }
            }
            if (!found) {
                verr(err, errlen, "frame %zu: fault label %s/%" PRIu32 " does not match any [fault] of source %" PRIu32
                     " in the config", i, cg_fault_kind_name((cg_fault_kind_t)f->fault), f->fault_id, f->source_id);
                return -1;
            }
        }
        if (f->send_offset_ns > b.max_send_offset_ns) b.max_send_offset_ns = f->send_offset_ns;
        if (f->capture_offset_ns < b.min_capture_offset_ns) b.min_capture_offset_ns = f->capture_offset_ns;
        if (f->capture_offset_ns > b.max_capture_offset_ns) b.max_capture_offset_ns = f->capture_offset_ns;
    }
    if (bounds != NULL) *bounds = b;
    return 0;
}
