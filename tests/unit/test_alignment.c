/* Multi-rate alignment by EVENT time: IMU 100 Hz, Radar 20 Hz, GPS 10 Hz. */
#include <stdlib.h>

#include "cg_test.h"
#include "cg_test_util.h"

typedef struct {
    uint64_t arrival;
    cg_frame_wire_t f;
} timed_frame_t;

static timed_frame_t g_stream[512];
static uint32_t g_count;
static cg_core_t g_core;
static collector_t g_col;

enum { OPT_DROP_RADAR_400 = 1, OPT_SKEW_GPS_500 = 2, OPT_DELAY_IMU_300 = 4, OPT_RADAR_DIES_AT_600 = 8 };

static void push(uint32_t src, uint64_t seq, uint64_t capture_ms_ns, uint64_t latency)
{
    timed_frame_t *t = &g_stream[g_count++];
    t->f = mkframe(src, 1, 1, seq, T0 + capture_ms_ns);
    t->arrival = T0 + capture_ms_ns + latency;
}

static int by_arrival(const void *a, const void *b)
{
    const timed_frame_t *x = (const timed_frame_t *)a;
    const timed_frame_t *y = (const timed_frame_t *)b;
    if (x->arrival != y->arrival) return x->arrival < y->arrival ? -1 : 1;
    return x->f.source_id < y->f.source_id ? -1 : (x->f.source_id > y->f.source_id);
}

static void build_stream(unsigned opts)
{
    g_count = 0;
    for (uint64_t k = 0; k < 100; ++k) {           /* IMU: every 10 ms, +1 ms latency */
        uint64_t lat = 1 * MS;
        if ((opts & OPT_DELAY_IMU_300) && k == 30) lat = 300 * MS; /* arrives at ~600 ms */
        push(1, k, k * 10 * MS, lat);
    }
    for (uint64_t k = 0; k < 20; ++k) {            /* Radar: every 50 ms, offset 2 ms, +5 ms latency */
        if ((opts & OPT_DROP_RADAR_400) && k == 8) continue;
        if ((opts & OPT_RADAR_DIES_AT_600) && k * 50 >= 600) continue;
        push(2, k, k * 50 * MS + 2 * MS, 5 * MS);
    }
    for (uint64_t k = 0; k < 10; ++k) {            /* GPS: every 100 ms, +40 ms latency */
        uint64_t cap = k * 100 * MS;
        if ((opts & OPT_SKEW_GPS_500) && k == 5) cap += 25 * MS;
        push(3, k, cap, 40 * MS);
    }
    qsort(g_stream, g_count, sizeof(g_stream[0]), by_arrival);
}

static void run(unsigned opts, int flush)
{
    cg_config_t cfg;
    cg_ingest_result_t r;
    CHECK(load_config_or_die(k_three_sensor_config, &cfg) == 0);
    collector_reset(&g_col);
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    cg_core_begin_session(&g_core, 1, T0);
    build_stream(opts);
    for (uint32_t i = 0; i < g_count; ++i) {
        cg_core_ingest(&g_core, &g_stream[i].f, 1, g_stream[i].arrival, i + 1u, &r);
        CHECK(r.status == CG_STATUS_OK);
    }
    if (flush) {
        cg_flush_result_t fr;
        cg_core_flush(&g_core, g_stream[g_count - 1u].arrival + 1u, &fr);
    }
}

static void test_clean_multirate(void)
{
    run(0, 0);
    /* all ten GPS windows close on watermark during ingest, each with skew = 2 ms (radar offset) */
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 10);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_INCOMPLETE], 0);
    for (uint32_t i = 0; i < g_col.n; ++i) {
        if (g_col.ev[i].type == CG_EV_ALIGN_OK) CHECK_EQ_U64(g_col.ev[i].value, 2 * MS);
    }
    CHECK_EQ_U64(g_col.by_type[CG_EV_ACCEPT], 130);
    CHECK_EQ_U64(g_core.stats.anomalies_total, 0);
    /* memory stays bounded: retention keeps only what open/future windows can use */
    CHECK(cg_core_queue_depth(&g_core) < 40u);
}

static void test_missing_member(void)
{
    const cg_event_t *e;
    run(OPT_DROP_RADAR_400, 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 9);
    e = collector_find(&g_col, CG_EV_NO_MATCH_IN_WINDOW, 2, T0 + 400 * MS);
    CHECK(e != NULL);
    /* 352 ms remains within retention: an open reference is not a watermark.
     * Nearest retained sample is 48 ms away, still outside tolerance (30 ms). */
    if (e != NULL) {
        CHECK_EQ_U64(e->capture_ns, T0 + 352 * MS);
        CHECK_EQ_U64(e->value, 48 * MS);
    }
    CHECK(collector_find(&g_col, CG_EV_ALIGN_INCOMPLETE, 3, T0 + 400 * MS) != NULL);
    CHECK_EQ_U64(g_col.by_type[CG_EV_GAP_PENDING], 1); /* radar sequence 7 -> 9 */
}

static void test_skew_exceeded(void)
{
    const cg_event_t *e;
    run(OPT_SKEW_GPS_500, 0);
    e = collector_find(&g_col, CG_EV_SKEW_EXCEEDED, 3, T0 + 525 * MS);
    CHECK(e != NULL);
    if (e != NULL) CHECK_EQ_U64(e->value, 23 * MS); /* 525 (GPS) - 502 (radar) */
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 9);
}

static void test_late_sample(void)
{
    run(OPT_DELAY_IMU_300, 0);
    /* window 300 closed without IMU (nearest 290/310 are 10 ms away > 5 ms) */
    CHECK(collector_find(&g_col, CG_EV_NO_MATCH_IN_WINDOW, 1, T0 + 300 * MS) != NULL);
    /* the delayed IMU sample is reported LATE, and the closed window is not rewritten */
    CHECK(collector_find(&g_col, CG_EV_LATE_SAMPLE, 1, 0) != NULL);
    CHECK(collector_find(&g_col, CG_EV_REORDERED, 1, 0) != NULL);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_INCOMPLETE], 1);
}

static void test_timeout_and_silence(void)
{
    uint64_t last = 0;
    run(OPT_RADAR_DIES_AT_600, 0);
    last = g_stream[g_count - 1u].arrival;
    /* windows >= 600 wait for radar; only the receive-time timeout can close them */
    CHECK(g_core.groups[0].pending_count == 3u); /* 700, 800, 900 (600 already timed out at 940 ms) */
    for (uint64_t t = last; t <= last + 1000 * MS; t += 50 * MS) cg_core_tick(&g_core, t);
    CHECK(collector_find(&g_col, CG_EV_WINDOW_TIMEOUT, 2, T0 + 600 * MS) != NULL);
    CHECK(collector_find(&g_col, CG_EV_SOURCE_SILENT, 2, 0) != NULL);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_SILENT], 2); /* radar, then IMU after the stream ends */
    CHECK(g_core.groups[0].pending_count == 0u);
    CHECK(g_core.groups[0].windows_timed_out >= 4u);
}

static void test_flush_closes_everything(void)
{
    run(OPT_RADAR_DIES_AT_600, 1);
    CHECK(g_core.groups[0].pending_count == 0u);
    CHECK_EQ_U64(g_core.groups[0].windows_closed, 10);
}

int main(void)
{
    RUN(test_clean_multirate);
    RUN(test_missing_member);
    RUN(test_skew_exceeded);
    RUN(test_late_sample);
    RUN(test_timeout_and_silence);
    RUN(test_flush_closes_everything);
    TEST_MAIN_END("test_alignment");
}
