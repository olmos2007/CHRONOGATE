/* Observation overhead of the monitor's own recording (host benchmark; integration plan "after 3").
 *
 *   overhead MODE N DRAIN_EVERY OUT_DIR
 *     MODE 0  no recording: events are only counted (the core alone);
 *     MODE 1  the monitor's recording: every event and window is copied into the log ring inside the
 *             measured path; the ring is drained (formatted, written to OUT_DIR) every DRAIN_EVERY
 *             batches OUTSIDE the measured path, as cg_monitor does after MsgReply.
 * Stream: three sources at 10 Hz in one group (tests/unit config), one batch of 3 frames per step,
 * 1 % of the steps drop a frame of source 2 (a gap, so anomaly events are recorded too).
 * Prints one line: measured-path latency percentiles (ingest + tick, including the ring copy),
 * drain time per drain, events written and dropped (a full ring drops the newest record and counts
 * it), and peak RSS (VmHWM). Background CPU load is applied from outside (scripts/overhead.sh). */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cg_log.h"
#include "cg_test_util.h"

static cg_core_t core;
static cg_log_t g_log;
static uint64_t counted;

static void count_event(void *ctx, const cg_event_t *ev) { (void)ctx; (void)ev; counted++; }
static void count_window(void *ctx, const cg_window_record_t *w) { (void)ctx; (void)w; counted++; }

static uint64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(4);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int cmp(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static long vm_hwm_kib(void)
{
    char line[256];
    long v = -1;
    FILE *f = fopen("/proc/self/status", "r");
    if (f == NULL) return -1;
    while (fgets(line, sizeof(line), f) != NULL)
        if (strncmp(line, "VmHWM:", 6) == 0) v = strtol(line + 6, NULL, 10);
    fclose(f);
    return v;
}

int main(int argc, char **argv)
{
    cg_config_t cfg;
    if (argc != 5) { fprintf(stderr, "usage: overhead MODE N DRAIN_EVERY OUT_DIR\n"); return 2; }
    const int mode = atoi(argv[1]);
    const uint64_t n = strtoull(argv[2], NULL, 10), every = strtoull(argv[3], NULL, 10);
    const uint64_t warm = n / 20u;
    uint64_t *lat = malloc(sizeof(uint64_t) * n);
    uint64_t *drain = malloc(sizeof(uint64_t) * (n / (every ? every : 1) + 2));
    uint64_t nd = 0;
    if (lat == NULL || drain == NULL || every == 0) return 2;
    if (load_config_or_die(k_three_sensor_config, &cfg)) return 2;
    if (mode == 1) {
        if (cg_log_open(&g_log, argv[4], "overhead") != 0) { fprintf(stderr, "cannot open logs\n"); return 2; }
        if (cg_core_init(&core, &cfg, cg_log_event_sink, &g_log)) return 2;
        cg_core_set_window_sink(&core, cg_log_window_sink, &g_log);
    } else {
        if (cg_core_init(&core, &cfg, count_event, NULL)) return 2;
        cg_core_set_window_sink(&core, count_window, NULL);
    }
    cg_core_begin_session(&core, 1, T0);
    uint64_t seq2 = 0;
    for (uint64_t i = 0; i < n + warm; i++) {
        const uint64_t stamp = T0 + i * 100 * MS;
        cg_frame_wire_t f[3];
        uint32_t k = 0;
        f[k++] = mkframe(1, 1, 1, i & 65535u, stamp);
        if (i % 100u != 37u) f[k++] = mkframe(2, 1, 1, seq2 & 65535u, stamp);   /* 1 % gaps */
        seq2++;
        f[k++] = mkframe(3, 1, 1, i & 65535u, stamp);
        cg_ingest_result_t r;
        const uint64_t t0 = now_ns();
        cg_core_ingest(&core, f, k, stamp + MS, i + 1, &r);
        cg_core_tick(&core, stamp + 2 * MS);
        const uint64_t t1 = now_ns();
        if (i >= warm) lat[i - warm] = t1 - t0;
        if (mode == 1 && (i + 1) % every == 0u) {
            const uint64_t d0 = now_ns();
            if (cg_log_drain(&g_log) != 0) return 5;
            if (i >= warm) drain[nd++] = now_ns() - d0;
        }
    }
    uint64_t written = 0, dropped = 0;
    if (mode == 1) {
        if (cg_log_close(&g_log, 0) != 0) return 6;
        written = g_log.ev_written + g_log.w_written;
        dropped = g_log.ev_dropped + g_log.w_dropped;
    } else {
        written = counted;
    }
    qsort(lat, n, sizeof(*lat), cmp);
    if (nd) qsort(drain, nd, sizeof(*drain), cmp);
    printf("OVERHEAD mode=%s n=%" PRIu64 " drain_every=%" PRIu64 " p50_ns=%" PRIu64 " p99_ns=%" PRIu64
           " p999_ns=%" PRIu64 " max_ns=%" PRIu64 " drain_p50_ns=%" PRIu64 " drain_max_ns=%" PRIu64
           " records=%" PRIu64 " dropped=%" PRIu64 " peak_rss_kib=%ld\n",
           mode == 1 ? "recorded" : "counted", n, every, lat[n / 2 - 1], lat[n * 99 / 100 - 1],
           lat[n * 999 / 1000 - 1], lat[n - 1], nd ? drain[nd / 2] : 0, nd ? drain[nd - 1] : 0,
           written, dropped, vm_hwm_kib());
    free(lat);
    free(drain);
    return 0;
}
