/* V3.3 B2 split/batch differential fuzz with automatic assertions (derived from the review tool
 * docs/history/handoff/v32_fuzz_split.c). The same frames at the same arrival times are ingested as multi-frame
 * batches and one frame per batch, under all three overflow policies, two reference lateness
 * contracts and three skew limits. Split delivery closes windows at other observation steps, so
 * outcomes may legitimately differ. Every differing window must be explained:
 *   AFTER_CLOSE  the closer sample the other run selected arrived after this run closed the window;
 *   FLAGGED      this run's window has evidence PARTIAL (a recorded significant loss, a reference
 *                contract breach or an early close);
 *   UNFLAGGED    anything else - the defect N32-01 was (742 such windows on V3.2) - fails the test.
 * Per window it also checks: verdict == cg_window_verdict(status, evidence), pressure consistent
 * with evidence_flags, skew_lower <= skew <= skew_upper.
 * Usage: test_split_fuzz [iterations] [v32]  (v32: adaptive/strict only, reference lateness 0). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cg_config.h"
#include "cg_core.h"
#include "cg_test.h"
#define MS 1000000ull
#define T0 1000000000ull
#define MAXF 400
#define MAXW 512
static uint64_t rng = 0xC0FFEE1234ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
typedef struct { uint64_t ref; uint32_t status, matched, flags, reason, ref_late, evidence; uint64_t skew;
                 int sel[2]; uint64_t selt[2]; unsigned close_idx; } wrec_t;
static wrec_t W[2][MAXW]; static unsigned NW[2]; static int cur; static unsigned g_idx;
static cg_core_t core;
typedef struct { cg_frame_wire_t f; uint64_t arrival; unsigned batch; } item_t;
static item_t it[MAXF];
static uint64_t ad(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
static void sink(void *c, const cg_event_t *e) { (void)c; (void)e; }
static void wsink(void *c, const cg_window_record_t *w) {
    (void)c; if (NW[cur] >= MAXW) return;
    wrec_t *r = &W[cur][NW[cur]++]; memset(r, 0, sizeof *r);
    CHECK_EQ_U64(w->verdict, cg_window_verdict(w->status, w->evidence));
    CHECK_EQ_U64(w->pressure, (w->evidence_flags & (CG_EVF_LOSS | CG_EVF_CONTRACT)) != 0u);
    CHECK_EQ_U64(w->evidence == CG_EVIDENCE_COMPLETE, w->evidence_flags == 0u && w->status != CG_WSTATUS_ABORTED);
    if (w->skew_valid) CHECK(w->skew_lower_ns <= w->skew_ns && w->skew_ns <= w->skew_upper_ns);
    r->ref = w->ref_ns; r->status = w->status; r->matched = w->matched; r->flags = w->evidence_flags; r->evidence = w->evidence;
    r->reason = w->close_reason; r->skew = w->skew_ns; r->close_idx = g_idx;
    const cg_align_group_t *g = &core.groups[0];
    for (unsigned k = 0; k < g->pending_count; ++k) if (g->pending[k].window_id == w->window_id) r->ref_late = g->pending[k].ref_late;
    for (unsigned mi = 0; mi < 2; ++mi) {
        const cg_align_member_t *m = &g->members[mi]; int best = -1;
        for (uint32_t i = 0; i < m->count; ++i) {
            uint64_t d = ad(m->samples[i].t_ns, w->ref_ns);
            if (d > m->tolerance_ns) continue;
            if (best < 0 || d < ad(m->samples[best].t_ns, w->ref_ns)) best = (int)i;
        }
        r->sel[mi] = best >= 0; r->selt[mi] = best >= 0 ? m->samples[best].t_ns : 0;
    }
}
static const char *cfgtxt =
 "[monitor]\nconfig_schema = 1\ntick = 50ms\noverflow_policy = %s\n[domain 1]\nkind = monotonic\n"
 "[source 1]\nname = IMU\ndomain = 1\nreorder_window = 64\nmax_lateness = 15ms\nrate_hz = 200\nretention = 1s\nsilence_timeout = 0\n"
 "[source 2]\nname = RADAR\ndomain = 1\nreorder_window = 64\nmax_lateness = 20ms\nrate_hz = 100\nretention = 2s\nsilence_timeout = 0\n"
 "[source 3]\nname = GPS\ndomain = 1\nreorder_window = 64\nmax_lateness = %s\nsilence_timeout = 0\n"
 "[group 1]\nreference = 3\nmembers = 1@5ms, 2@30ms\nmax_skew = %s\ntimeout = 300ms\n";
static int run(const cg_config_t *cfg, int split, unsigned n, unsigned nb) {
    cg_ingest_result_t r; cg_flush_result_t fl; unsigned i = 0, bid = 1; int busy = 0;
    cur = split; NW[cur] = 0;
    cg_core_init(&core, cfg, sink, NULL); cg_core_set_window_sink(&core, wsink, NULL); cg_core_begin_session(&core, 1, T0);
    for (unsigned b = 0; b < nb; ++b) {
        cg_frame_wire_t fr[32]; unsigned k = 0, first = i; uint64_t arr = 0;
        while (i < n && it[i].batch == b) { fr[k++] = it[i].f; arr = it[i].arrival; ++i; }
        if (k == 0) continue;
        if (!split) { g_idx = first; cg_core_ingest(&core, fr, k, arr, bid++, &r); busy |= r.status != 0; }
        else for (unsigned j = 0; j < k; ++j) { g_idx = first + j; cg_core_ingest(&core, &fr[j], 1, arr, bid++, &r); busy |= r.status != 0; }
    }
    g_idx = n; cg_core_flush(&core, it[n - 1].arrival + 1000 * MS, &fl);
    return busy;
}
/* frame index of a member sample with time t */
static int frame_of(uint32_t src, uint64_t t, unsigned n) { for (unsigned a = 0; a < n; ++a) if (it[a].f.source_id == src && it[a].f.capture_timestamp_raw == t) return (int)a; return -1; }
int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 2000;
    const int v32_mix = argc > 2 && strcmp(argv[2], "v32") == 0; /* only the V3.2 review's configurations */
    const char *skews[] = {"20ms", "3ms", "8ms"}, *pols[] = {"backpressure", "strict_backpressure", "drop_oldest"};
    const char *reflat[] = {"0", "10ms"};
    long compared = 0, busy_skips = 0, diffs = 0, cat[8] = {0};
    for (long itn = 0; itn < iters; ++itn) {
        cg_config_t cfg; char err[200], txt[2048];
        const char *pol = pols[rnd() % (v32_mix ? 2u : 3u)], *rl = reflat[v32_mix ? 0u : rnd() % 2u];
        snprintf(txt, sizeof txt, cfgtxt, pol, rl, skews[rnd() % 3]);
        if (cg_config_parse_string(txt, &cfg, err, sizeof err) != 0) { printf("cfg %s\n", err); return 1; }
        unsigned n = 0; uint64_t seq[4] = {0};
        struct { uint64_t t, a; uint32_t s; } raw[MAXF];
        for (uint32_t s = 1; s <= 3; ++s) {
            uint64_t t = T0 + (rnd() % 10) * MS;
            const uint64_t step_lo = s == 1 ? 2 : 5, step_hi = s == 1 ? 12 : s == 2 ? 40 : 60;
            const uint64_t lat = (rnd() % 61) * MS / 2;
            while (t < T0 + 800 * MS && n < MAXF) {
                raw[n].t = t; raw[n].s = s; raw[n].a = t + lat + (rnd() % 8) * MS + ((rnd() % 6) == 0 ? (rnd() % 61) * MS : 0); ++n;
                t += (step_lo + rnd() % (step_hi - step_lo + 1)) * MS;
            }
        }
        for (unsigned a = 1; a < n; ++a) for (unsigned b = a; b > 0 && raw[b - 1].a > raw[b].a; --b) { __typeof__(raw[0]) x = raw[b]; raw[b] = raw[b - 1]; raw[b - 1] = x; }
        unsigned nb = 0, left = 0; uint64_t arr = 0;
        for (unsigned a = 0; a < n; ++a) {
            if (left == 0) { left = 1 + rnd() % 8; arr = raw[a].a; ++nb; }
            if (raw[a].a > arr) arr = raw[a].a;
            it[a].batch = nb - 1; it[a].arrival = arr; --left;
            memset(&it[a].f, 0, sizeof it[a].f);
            it[a].f.source_id = raw[a].s; it[a].f.clock_domain_id = 1; it[a].f.source_boot_id = 1;
            it[a].f.sequence = seq[raw[a].s]++; it[a].f.capture_timestamp_raw = raw[a].t;
        }
        for (unsigned a = n; a-- > 0;) { if (a + 1 < n && it[a + 1].batch == it[a].batch) it[a].arrival = it[a + 1].arrival; }
        int b0 = run(&cfg, 0, n, nb), b1 = run(&cfg, 1, n, nb);
        if (b0 || b1) { busy_skips++; continue; }
        compared++;
        for (unsigned x = 0; x < NW[0]; ++x) for (unsigned y = 0; y < NW[1]; ++y) {
            if (W[0][x].ref != W[1][y].ref) continue;
            wrec_t *A = &W[0][x], *B = &W[1][y];
            if (A->status == B->status && A->matched == B->matched && A->skew == B->skew) break;
            diffs++;
            /* for each run and member: if the other run selected a closer sample, why not this one? */
            int c = 0; /* 0 = explained-by-close, 1 = flagged loss, 2 = UNFLAGGED */
            for (int run_i = 0; run_i < 2; ++run_i) {
                wrec_t *me = run_i ? B : A, *other = run_i ? A : B;
                for (int mi = 0; mi < 2; ++mi) {
                    if (!other->sel[mi]) continue;
                    if (me->sel[mi] && ad(me->selt[mi], me->ref) <= ad(other->selt[mi], me->ref)) continue;
                    int fi = frame_of(mi + 1, other->selt[mi], n);
                    if (fi >= (int)me->close_idx) { if (c < 1) c = 0; continue; } /* arrived after this run closed the window */
                    if (me->flags) { if (c < 1) c = 1; } else c = 2;
                }
            }
            cat[c]++;
            if (c == 2 && cat[2] <= 5) fprintf(stderr, "  UNFLAGGED case %ld ref=+%llu ms\n", itn, (unsigned long long)((A->ref - T0) / MS));
            break;
        }
    }
    printf("split fuzz: %ld cases, %ld compared, %ld skipped (BUSY), %ld differing windows: %ld AFTER_CLOSE, %ld FLAGGED, %ld UNFLAGGED\n",
           iters, compared, busy_skips, diffs, cat[0], cat[1], cat[2]);
    CHECK_EQ_U64(cat[2], 0);
    CHECK(compared * 2 > iters);   /* the property must actually be exercised */
    CHECK(diffs > 0);              /* ... including differing windows (non-vacuous classification) */
    TEST_MAIN_END("test_split_fuzz");
}
