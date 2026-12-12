/* Build from the root of the V3.2 tree after a CMake build in ./build:
 *   cc -std=gnu11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=address,undefined -Iinclude fuzz_split.c build/libcg_core.a -lm -o fuzz_split
 * Review tool, not part of the repository. */
/* Property fuzz (review only): the same frames at the same arrival times, sent either as multi-frame
 * batches or one frame per batch. Where a window outcome differs, the run with the worse outcome
 * should at least mark the window pressure=1 (possible incompleteness). Cases with BUSY are skipped. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cg_config.h"
#include "cg_core.h"
#define MS 1000000ull
#define T0 1000000000ull
#define MAXF 400
#define MAXW 512
static uint64_t rng = 0xC0FFEE1234ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
typedef struct { uint64_t ref, wid; uint32_t status, matched, pressure, reason; uint64_t skew; } wrec_t;
static wrec_t W[2][MAXW]; static unsigned NW[2]; static int cur;
static cg_core_t core;
typedef struct { uint64_t t, closed_ref, seq, next_wid; uint32_t src; int dropped; } late_t;
static late_t L[2][4096]; static unsigned NL[2];
static void sink(void *c, const cg_event_t *e) {
    (void)c;
    if (e->type == CG_EV_LATE_SAMPLE && (e->source_id == 1 || e->source_id == 2) && NL[cur] < 4096 && core.groups[0].has_closed) {
        L[cur][NL[cur]].t = e->capture_ns; L[cur][NL[cur]].src = e->source_id; L[cur][NL[cur]].closed_ref = core.groups[0].last_closed_ref_ns; L[cur][NL[cur]].seq = e->sequence; L[cur][NL[cur]].next_wid = core.groups[0].next_window_id; L[cur][NL[cur]].dropped = -1; NL[cur]++;
    }
}
static void wsink(void *c, const cg_window_record_t *w) {
    (void)c; if (NW[cur] < MAXW) { wrec_t *r = &W[cur][NW[cur]++]; r->ref = w->ref_ns; r->wid = w->window_id; r->status = w->status; r->matched = w->matched;
    r->pressure = w->pressure; r->reason = w->close_reason; r->skew = w->skew_ns; }
}
static const char *cfgtxt =
 "[monitor]\nconfig_schema = 1\ntick = 50ms\noverflow_policy = %s\n[domain 1]\nkind = monotonic\n"
 "[source 1]\nname = IMU\ndomain = 1\nreorder_window = 64\nmax_lateness = 15ms\nretention = 1s\nsilence_timeout = 0\n"
 "[source 2]\nname = RADAR\ndomain = 1\nreorder_window = 64\nmax_lateness = 20ms\nretention = 2s\nsilence_timeout = 0\n"
 "[source 3]\nname = GPS\ndomain = 1\nreorder_window = 64\nmax_lateness = 0\nsilence_timeout = 0\n"
 "[group 1]\nreference = 3\nmembers = 1@5ms, 2@30ms\nmax_skew = %s\ntimeout = 300ms\n";
typedef struct { cg_frame_wire_t f; uint64_t arrival; unsigned batch; } item_t;
static item_t it[MAXF];

static void mark_dropped(void) {
    for (unsigned q = 0; q < NL[cur]; ++q) {
        if (L[cur][q].dropped >= 0) continue;
        const cg_align_member_t *m = &core.groups[0].members[L[cur][q].src - 1];
        int found = 0;
        for (uint32_t i = 0; i < m->count; ++i) if (m->samples[i].t_ns == L[cur][q].t && m->samples[i].sequence == L[cur][q].seq) found = 1;
        L[cur][q].dropped = !found;
    }
}
static int run(const cg_config_t *cfg, int split, unsigned n, unsigned nb) {
    cg_ingest_result_t r; cg_flush_result_t fl; unsigned i = 0, bid = 1; int busy = 0;
    cur = split; NW[cur] = 0; NL[cur] = 0;
    cg_core_init(&core, cfg, sink, NULL); cg_core_set_window_sink(&core, wsink, NULL); cg_core_begin_session(&core, 1, T0);
    for (unsigned b = 0; b < nb; ++b) {
        cg_frame_wire_t fr[32]; unsigned k = 0; uint64_t arr = 0;
        while (i < n && it[i].batch == b) { fr[k++] = it[i].f; arr = it[i].arrival; ++i; }
        if (k == 0) continue;
        if (!split) { cg_core_ingest(&core, fr, k, arr, bid++, &r); busy |= r.status != 0; mark_dropped(); }
        else for (unsigned j = 0; j < k; ++j) { cg_core_ingest(&core, &fr[j], 1, arr, bid++, &r); busy |= r.status != 0; mark_dropped(); }
    }
    cg_core_flush(&core, it[n - 1].arrival + 1000 * MS, &fl);
    return busy;
}

int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 2000;
    const char *skews[] = {"20ms", "3ms", "8ms"};
    long compared = 0, diffs = 0, unflagged = 0, busy_skips = 0, lost_unflagged[2] = {0, 0}, lost_any[2] = {0, 0}, flip[2] = {0, 0};
    int shown = 0;
    for (long itn = 0; itn < iters; ++itn) {
        cg_config_t cfg; char err[200], txt[2048];
        snprintf(txt, sizeof txt, cfgtxt, (rnd() & 1) ? "backpressure" : "strict_backpressure", skews[rnd() % 3]);
        if (cg_config_parse_string(txt, &cfg, err, sizeof err) != 0) { printf("cfg %s\n", err); return 1; }
        /* random streams: GPS refs every 5..60 ms, IMU every 2..12 ms, RADAR every 5..40 ms, each with
         * latency 0..60 ms; frames sorted by arrival and grouped in batches of 1..8 with a shared arrival */
        unsigned n = 0; uint64_t seq[4] = {0};
        struct { uint64_t t, a; uint32_t s; } raw[MAXF];
        for (uint32_t s = 1; s <= 3; ++s) {
            uint64_t t = T0 + (rnd() % 10) * MS;
            const uint64_t step_lo = s == 1 ? 2 : s == 2 ? 5 : 5, step_hi = s == 1 ? 12 : s == 2 ? 40 : 60;
            const uint64_t lat = (rnd() % 61) * MS / 2;
            while (t < T0 + 800 * MS && n < MAXF) {
                raw[n].t = t; raw[n].s = s; raw[n].a = t + lat + (rnd() % 8) * MS + ((rnd() % 6) == 0 ? (rnd() % 61) * MS : 0); ++n;
                t += (step_lo + rnd() % (step_hi - step_lo + 1)) * MS;
            }
        }
        /* sort by arrival (insertion sort, stable) */
        for (unsigned a = 1; a < n; ++a) { for (unsigned b = a; b > 0 && raw[b - 1].a > raw[b].a; --b) { __typeof__(raw[0]) x = raw[b]; raw[b] = raw[b - 1]; raw[b - 1] = x; } }
        unsigned nb = 0, left = 0;
        uint64_t arr = 0;
        for (unsigned a = 0; a < n; ++a) {
            if (left == 0) { left = 1 + rnd() % 8; arr = raw[a].a; ++nb; }
            if (raw[a].a > arr) arr = raw[a].a;
            it[a].batch = nb - 1; it[a].arrival = arr; --left;
            memset(&it[a].f, 0, sizeof it[a].f);
            it[a].f.source_id = raw[a].s; it[a].f.clock_domain_id = 1; it[a].f.source_boot_id = 1;
            it[a].f.sequence = seq[raw[a].s]++; it[a].f.capture_timestamp_raw = raw[a].t;
        }
        /* one arrival per batch: the latest member arrival */
        for (unsigned a = n; a-- > 0;) { if (a + 1 < n && it[a + 1].batch == it[a].batch) it[a].arrival = it[a + 1].arrival; }
        int b0 = run(&cfg, 0, n, nb), b1 = run(&cfg, 1, n, nb);
        if (b0 || b1) { busy_skips++; continue; }
        compared++;
        for (int mode = 0; mode < 2; ++mode) {
            for (unsigned q = 0; q < NL[mode]; ++q) {
                const uint64_t tol = L[mode][q].src == 1 ? 5 * MS : 30 * MS;
                for (unsigned x = 0; x < NW[mode]; ++x) {
                    const uint64_t r = W[mode][x].ref, t = L[mode][q].t;
                    if (r <= L[mode][q].closed_ref || L[mode][q].dropped != 1 || W[mode][x].wid < L[mode][q].next_wid) continue;
                    if ((r > t ? r - t : t - r) > tol) continue;
                    lost_any[mode]++;
                    if (!W[mode][x].pressure) {
                        lost_unflagged[mode]++;
                        if (W[mode][x].status == CG_WSTATUS_SKEW_EXCEEDED || W[mode][x].status == CG_WSTATUS_INCOMPLETE) flip[mode]++;
                    }
                }
            }
        }
        for (unsigned x = 0; x < NW[0]; ++x) {
            for (unsigned y = 0; y < NW[1]; ++y) {
                if (W[0][x].ref != W[1][y].ref) continue;
                if (W[0][x].status == W[1][y].status && W[0][x].matched == W[1][y].matched && W[0][x].skew == W[1][y].skew) break;
                diffs++;
                /* the split run (worse delivery) must flag pressure if it lost information */
                if (!W[1][y].pressure) {
                    unflagged++;
                    if (shown < 4) {
                        shown++;
                        printf("  case %ld ref=+%llu.%03llu ms batched: %s m=%u skew=%llu us p=%u | split: %s m=%u skew=%llu us p=%u\n", itn,
                               (unsigned long long)((W[0][x].ref - T0) / MS), (unsigned long long)((W[0][x].ref - T0) % MS / 1000),
                               cg_window_status_name(W[0][x].status), W[0][x].matched, (unsigned long long)(W[0][x].skew / 1000), W[0][x].pressure,
                               cg_window_status_name(W[1][y].status), W[1][y].matched, (unsigned long long)(W[1][y].skew / 1000), W[1][y].pressure);
                    }
                }
                break;
            }
        }
    }
    printf("late member samples dropped although a later-opened window lies within tolerance: batched %ld (%ld with pressure=0, %ld of those windows SKEW_EXCEEDED/INCOMPLETE), split %ld (%ld pressure=0, %ld bad status)\n",
           lost_any[0], lost_unflagged[0], flip[0], lost_any[1], lost_unflagged[1], flip[1]);
    printf("split fuzz: %ld cases, %ld compared (no BUSY), %ld skipped (BUSY), %ld differing windows, %ld of them without pressure flag\n",
           iters, compared, busy_skips, diffs, unflagged);
    return 0;
}
