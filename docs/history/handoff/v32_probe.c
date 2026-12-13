/* Build from the root of the V3.2 tree after a CMake build in ./build:
 *   cc -std=gnu11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=address,undefined -Iinclude probe32.c build/libcg_core.a -lm -o probe32
 * Review tool, not part of the repository. */
/* V3.2 review probes (not part of the repository). */
#include <stdio.h>
#include <string.h>
#include "cg_alignment.h"
#include "cg_budget.h"
#include "cg_config.h"
#include "cg_core.h"
#include "cg_sha256.h"
#define MS 1000000ull
#define T0 1000000000ull
static cg_core_t core;
static unsigned evicted_at_t0, nwin, n_late, n_evicted;
static cg_window_record_t last;
static cg_window_record_t wins[64];
static void sink(void *c, const cg_event_t *e) {
    (void)c;
    if (e->type == CG_EV_SAMPLE_EVICTED) { n_evicted++; if (e->capture_ns == T0) evicted_at_t0++; }
    if (e->type == CG_EV_LATE_SAMPLE) n_late++;
}
static void wsink(void *c, const cg_window_record_t *w) { (void)c; if (nwin < 64) wins[nwin] = *w; nwin++; last = *w; }
static const char *cfgtxt =
 "[monitor]\nconfig_schema = 1\ntick = 50ms\noverflow_policy = %s\n[domain 1]\nkind = monotonic\n"
 "[source 1]\nname = IMU\ndomain = 1\nreorder_window = 64\nmax_lateness = 15ms\nretention = 5s\nsilence_timeout = 0\n"
 "[source 2]\nname = RADAR\ndomain = 1\nmax_lateness = 20ms\nsilence_timeout = 0\n"
 "[source 3]\nname = GPS\ndomain = 1\nmax_lateness = 0\nsilence_timeout = 0\n"
 "[group 1]\nreference = 3\nmembers = 1@5ms, 2@30ms\nmax_skew = %s\ntimeout = 300ms\n";
static const char *g_skew = "20ms";
static cg_frame_wire_t fr(uint32_t s, uint64_t seq, uint64_t t) { cg_frame_wire_t f; memset(&f,0,sizeof f); f.source_id=s; f.clock_domain_id=1; f.source_boot_id=1; f.sequence=seq; f.capture_timestamp_raw=t; return f; }
static void start(const char *policy) {
    cg_config_t cfg; char err[200], txt[2048];
    snprintf(txt, sizeof txt, cfgtxt, policy, g_skew);
    if (cg_config_parse_string(txt, &cfg, err, sizeof err) != 0) { printf("config: %s\n", err); return; }
    evicted_at_t0 = 0; nwin = 0; n_late = 0; n_evicted = 0;
    cg_core_init(&core, &cfg, sink, NULL); cg_core_set_window_sink(&core, wsink, NULL); cg_core_begin_session(&core, 1, T0);
}

static void order_case(int gps_first) {
    cg_ingest_result_t r; cg_frame_wire_t b[32]; uint64_t seq = 0;
    const uint64_t burst = T0 + 3000 * MS;
    start("backpressure");
    while (seq < 256) { for (int i = 0; i < 32; ++i, ++seq) b[i] = fr(1, seq, T0 + seq * 10 * MS); cg_core_ingest(&core, b, 32, burst, 1, &r); }
    cg_frame_wire_t imu = fr(1, seq, T0 + seq * 10 * MS), gps = fr(3, 0, T0);
    b[0] = gps_first ? gps : imu; b[1] = gps_first ? imu : gps;
    cg_core_ingest(&core, b, 2, burst + 300 * MS, 2, &r);
    cg_flush_result_t f; cg_core_flush(&core, burst + 301 * MS, &f);
    printf("  N-01 order %-8s status=%s, IMU@T0 evicted=%u, window matched=%u/2 pressure=%u status=%s\n",
           gps_first ? "GPS,IMU" : "IMU,GPS", r.status == 0 ? "OK" : "BUSY", evicted_at_t0, last.matched, last.pressure,
           cg_window_status_name(last.status));
}

/* Hypothesis L: a late member sample that is not needed now is dropped without a lost-ring entry.
 * A reference that arrives in a LATER batch then sees a worse (or no) sample and pressure=0. */
static const char *g_pol = "backpressure";
static void late_member_case(int same_batch) {
    cg_ingest_result_t r; cg_frame_wire_t b[4]; cg_flush_result_t f;
    start(g_pol);
    /* window A at T0: GPS T0, IMU T0, RADAR T0; IMU watermark later passes -> closes READY */
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
    cg_core_ingest(&core, b, 3, T0 + 1 * MS, 1, &r);
    b[0] = fr(1, 1, T0 + 40 * MS); b[1] = fr(2, 1, T0 + 60 * MS);  /* watermarks pass T0+tol */
    cg_core_ingest(&core, b, 2, T0 + 61 * MS, 2, &r);
    unsigned closed_before = nwin;
    /* IMU T0+4ms: <= IMU closed horizon (T0+5ms) -> late. A GPS reference at T0+4ms may follow. */
    if (same_batch) {
        b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS); b[2] = fr(3, 1, T0 + 4 * MS);
        cg_core_ingest(&core, b, 3, T0 + 62 * MS, 3, &r);
    } else {
        b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS);
        cg_core_ingest(&core, b, 2, T0 + 62 * MS, 3, &r);
        b[0] = fr(3, 1, T0 + 4 * MS);
        cg_core_ingest(&core, b, 1, T0 + 63 * MS, 4, &r);
    }
    cg_core_flush(&core, T0 + 400 * MS, &f);
    printf("  late IMU T0+4ms, GPS T0+4ms %-15s: windows closed before=%u, late events=%u; window@T0+4ms: matched=%u/2 "
           "skew=%llu us status=%s pressure=%u\n", same_batch ? "same batch" : "next batch", closed_before, n_late,
           last.matched, (unsigned long long)(last.skew_ns / 1000), cg_window_status_name(last.status), last.pressure);
}

/* Hypothesis P: phantom (late, never opened) reference reservations. In strict mode, a late reference
 * in a batch makes admission count its slot need; also a late member next to it is stored and kept. */
static void phantom_case(void) {
    cg_ingest_result_t r; cg_frame_wire_t b[4]; cg_flush_result_t f;
    start("backpressure");
    b[0] = fr(3, 0, T0 + 100 * MS); b[1] = fr(1, 0, T0 + 100 * MS); b[2] = fr(2, 0, T0 + 100 * MS);
    cg_core_ingest(&core, b, 3, T0 + 101 * MS, 1, &r);
    b[0] = fr(1, 1, T0 + 140 * MS); b[1] = fr(2, 1, T0 + 160 * MS);
    cg_core_ingest(&core, b, 2, T0 + 161 * MS, 2, &r);
    /* GPS at T0+50ms: older than last closed reference -> LATE, no window. IMU T0+50 next to it is late too. */
    b[0] = fr(1, 2, T0 + 50 * MS); b[1] = fr(3, 1, T0 + 50 * MS);
    unsigned before = core.groups[0].members[0].count;
    cg_core_ingest(&core, b, 2, T0 + 162 * MS, 3, &r);
    unsigned after = core.groups[0].members[0].count;
    cg_core_flush(&core, T0 + 400 * MS, &f);
    printf("  late GPS T0+50ms (no window opens) + late IMU T0+50ms: IMU buffer %u -> %u after the batch "
           "(retention drops it: harmless), late events=%u, windows=%u\n", before, after, n_late, nwin);
}

static void strict_case(void) {
    cg_ingest_result_t r; cg_frame_wire_t b[32]; uint64_t seq = 0; unsigned busy = 0, ok = 0;
    const uint64_t burst = T0 + 3000 * MS;
    start("strict_backpressure");
    while (seq < 256) { for (int i = 0; i < 32; ++i, ++seq) b[i] = fr(1, seq, T0 + seq * 10 * MS); cg_core_ingest(&core, b, 32, burst, 1, &r); }
    for (int k = 0; k < 5; ++k) {
        b[0] = fr(1, seq + k, T0 + (seq + k) * 10 * MS);
        cg_core_ingest(&core, b, 1, burst + (uint64_t)(k + 1) * 1000 * MS, 2 + k, &r);
        if (r.status == 0) ok++; else busy++;
    }
    printf("  strict: IMU buffer full (256), no reference yet: 5 later single-frame batches over 5 s -> "
           "OK=%u BUSY=%u, IMU count=%u\n", ok, busy, core.groups[0].members[0].count);
}

int main(void) {
    puts("A. N-01 (commit vs dry run protection):");
    order_case(1); order_case(0);
    puts("L. late member sample, reference in same or next batch:");
    late_member_case(1); late_member_case(0);
    g_skew = "3ms"; puts("  with max_skew = 3ms:"); late_member_case(1); late_member_case(0); g_skew = "20ms";
    g_pol = "drop_oldest"; g_skew = "3ms"; puts("  drop_oldest, max_skew = 3ms:"); late_member_case(1); g_pol = "strict_backpressure"; puts("  strict_backpressure, max_skew = 3ms:"); late_member_case(1); late_member_case(0); g_pol = "backpressure"; g_skew = "20ms";
    puts("P. phantom reservation from a late reference:");
    phantom_case();
    puts("S. strict_backpressure liveness:");
    strict_case();

    puts("B. budget decisions as cg_replay uses them now:");
    {
        cg_budget_t b; uint64_t t = 0, p = 0;
        cg_budget_init(&b, 1000 * 1000 * MS);
        cg_budget_clear_phase(&b);
        cg_budget_ipc(&b, 0, 2000 * MS, &t);
        printf("  N-02 first MsgSend of a batch gets %llu ms with --ipc-timeout-ms 2000\n", (unsigned long long)(t / MS));
        cg_budget_on_busy(&b, 1, 0, 1000 * MS);
        printf("  N-03 --retry-sleep-us 0 -> retry() = %s pause=%llu\n",
               cg_budget_retry(&b, 0, 1, 20, 0, &p) == CG_BUDGET_OK ? "OK" : "EXPIRED", (unsigned long long)p);
        cg_budget_init(&b, 1000 * MS);
        printf("  S-06 1 ns before the run deadline: ipc() = %s\n",
               cg_budget_ipc(&b, 1000 * MS - 1, 2000 * MS, &t) == CG_BUDGET_OK ? "OK" : "EXPIRED");
        /* the meaning of 0 */
        cg_budget_init(&b, 1000 * 1000 * MS);
        cg_budget_set_phase(&b, 0, 0);
        printf("  set_phase(limit 0) -> phase_deadline=%s\n", b.phase_deadline_ns == UINT64_MAX ? "UNLIMITED" : "now");
        cg_budget_init(&b, 1000 * 1000 * MS);
        cg_budget_on_busy(&b, 1, 0, 0);
        printf("  on_busy(limit 0)   -> phase_deadline=%s; retry()=%s\n", b.phase_deadline_ns == UINT64_MAX ? "UNLIMITED" : "now",
               cg_budget_retry(&b, 0, 1, 20, 1 * MS, &p) == CG_BUDGET_OK ? "OK" : "EXPIRED");
        cg_budget_init(&b, 1000 * 1000 * MS);
        printf("  ipc(local 0) -> %s\n", cg_budget_ipc(&b, 0, 0, &t) == CG_BUDGET_OK ? "OK" : "EXPIRED");
    }

    puts("F. config digest extremes (S-05):");
    {
        const char *base =
          "[monitor]\nconfig_schema = 1\n[domain 1]\nkind = monotonic\n[source 4294967295]\ndomain = 1\nboot_id = 1\n"
          "[fault 4294967295]\ntype = restart\nsource = 4294967295\nat = 18446744073709551615\ncount = 18446744073709551615\n"
          "value = -9223372036854775807\nnew_boot_id = 18446744073709551615\nrestart_seq = %s\n";
        char t1[1024], t2[1024]; cg_config_t c1, c2; uint8_t d1[32], d2[32]; char e1[200], e2[200];
        snprintf(t1, sizeof t1, base, "18446744073709551615"); snprintf(t2, sizeof t2, base, "18446744073709551614");
        int ok1 = cg_config_parse_string(t1, &c1, e1, sizeof e1), ok2 = cg_config_parse_string(t2, &c2, e2, sizeof e2);
        if (ok1 || ok2) printf("  parse: %s / %s\n", e1, e2);
        else { cg_config_digest(&c1, d1); cg_config_digest(&c2, d2);
               printf("  restart_seq ...615 vs ...614: configs differ=%d, digests equal=%d\n",
                      c1.faults[0].restart_seq != c2.faults[0].restart_seq, memcmp(d1, d2, 32) == 0); }
    }
    return 0;
}
