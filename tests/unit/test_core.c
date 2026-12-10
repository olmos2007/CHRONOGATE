#include "cg_test.h"
#include "cg_test_util.h"

static cg_core_t g_core;
static collector_t g_col;

static void init_core(const char *extra)
{
    cg_config_t cfg;
    char text[4096];
    (void)snprintf(text, sizeof(text), "%s%s", k_three_sensor_config, extra);
    CHECK(load_config_or_die(text, &cfg) == 0);
    collector_reset(&g_col);
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    cg_core_begin_session(&g_core, 1, T0);
}

static void ingest1(cg_frame_wire_t f, uint64_t arrival, cg_ingest_result_t *r)
{
    cg_core_ingest(&g_core, &f, 1, arrival, 1, r);
}

static void test_unknown_clock_and_source(void)
{
    cg_ingest_result_t r;
    const cg_event_t *e;
    init_core("");
    ingest1(mkframe(4, 9, 1, 0, 123), T0, &r);
    ingest1(mkframe(4, 9, 1, 1, 456), T0 + MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLOCK_DOMAIN_UNKNOWN], 1); /* transition only, no flood */
    e = collector_find(&g_col, CG_EV_ACCEPT, 4, 0);
    CHECK(e != NULL);
    if (e != NULL) { CHECK(e->map_valid == 0u); CHECK(e->age_ns == CG_AGE_UNKNOWN); }
    /* a frame claiming another domain than its source's is rejected (P1-02) */
    ingest1(mkframe(1, 77, 1, 0, T0), T0 + MS, &r);
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLOCK_DOMAIN_MISMATCH], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLOCK_DOMAIN_UNKNOWN], 1);
    /* unknown source and out-of-range sequence are rejected */
    ingest1(mkframe(42, 1, 1, 0, T0), T0, &r);
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_UNKNOWN_SOURCE], 1);
    ingest1(mkframe(2, 1, 1, 70000, T0), T0, &r); /* 16-bit source */
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_INVALID_FRAME], 1);
    CHECK_EQ_U64(g_core.stats.frames_rejected, 3);
}

static void test_age_future_and_max_age(void)
{
    cg_ingest_result_t r;
    const cg_event_t *e;
    init_core("[source 5]\nname = OLD\ndomain = 1\nmax_age = 10ms\n");
    ingest1(mkframe(5, 1, 1, 0, T0), T0 + 3 * MS, &r);
    e = collector_find(&g_col, CG_EV_ACCEPT, 5, 0);
    CHECK(e != NULL);
    if (e != NULL) CHECK(e->age_ns == (int64_t)(3 * MS));
    ingest1(mkframe(5, 1, 1, 1, T0 + 10 * MS), T0 + 25 * MS, &r);
    e = collector_find(&g_col, CG_EV_AGE_EXCEEDED, 5, 0);
    CHECK(e != NULL);
    if (e != NULL) CHECK_EQ_U64(e->value, 15 * MS);
    /* capture after arrival: no unsigned wrap, flagged as future */
    ingest1(mkframe(5, 1, 1, 2, T0 + 100 * MS), T0 + 30 * MS, &r);
    e = collector_find(&g_col, CG_EV_FUTURE_TIMESTAMP, 5, 0);
    CHECK(e != NULL);
    if (e != NULL) CHECK_EQ_U64(e->value, 70 * MS);
}

static void test_backpressure_is_atomic(void)
{
    cg_ingest_result_t r;
    cg_frame_wire_t batch[CG_MAX_BATCH];
    uint64_t seq = 0;
    uint64_t accepted_before;
    const uint64_t burst_at = T0 + 5000 * MS; /* one burst: no sample has waited the group timeout */
    init_core("");
    g_core.groups[0].members[0].retention_ns = UINT64_MAX; /* no GPS, nothing evicts IMU */
    while (cg_align_free_slots(&g_core.groups[0], 0) >= CG_MAX_BATCH) {
        for (uint32_t i = 0; i < CG_MAX_BATCH; ++i, ++seq) batch[i] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 1, &r);
        CHECK(r.status == CG_STATUS_OK);
    }
    accepted_before = g_core.stats.frames_accepted;
    for (uint32_t i = 0; i < CG_MAX_BATCH; ++i) batch[i] = mkframe(1, 1, 1, seq + i, T0 + (seq + i) * 10 * MS);
    cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 2, &r);
    CHECK(r.status == CG_STATUS_BUSY);
    CHECK_EQ_U64(r.accepted, 0);
    CHECK_EQ_U64(g_core.stats.frames_accepted, accepted_before);
    CHECK_EQ_U64(g_core.sources[0].seq.high_water, seq - 1u); /* sequence state untouched */
    CHECK_EQ_U64(g_col.by_type[CG_EV_BACKPRESSURE], 1);
    CHECK_EQ_U64(g_core.stats.busy_batches, 1);
}

static void test_drop_oldest_policy(void)
{
    cg_ingest_result_t r;
    cg_frame_wire_t batch[CG_MAX_BATCH];
    uint64_t seq = 0;
    init_core("");
    g_core.cfg.overflow_policy = CG_OVERFLOW_DROP_OLDEST;
    g_core.groups[0].reclaim_on_full = 0; /* the group caches the policy at init */
    g_core.groups[0].members[0].retention_ns = UINT64_MAX;
    for (int b = 0; b < 10; ++b) {
        for (uint32_t i = 0; i < CG_MAX_BATCH; ++i, ++seq) batch[i] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, T0 + seq * 10 * MS, 1, &r);
        CHECK(r.status == CG_STATUS_OK);
    }
    CHECK_EQ_U64(g_col.by_type[CG_EV_QUEUE_OVERFLOW], 320u - CG_SOURCE_BUFFER_CAPACITY);
    CHECK(cg_align_depth(&g_core.groups[0]) == CG_SOURCE_BUFFER_CAPACITY);
}

static void test_duplicate_restart_and_disconnect(void)
{
    cg_ingest_result_t r;
    init_core("");
    ingest1(mkframe(2, 1, 1, 10, T0), T0 + MS, &r);
    ingest1(mkframe(2, 1, 1, 10, T0), T0 + 2 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_DUPLICATE], 1);
    CHECK_EQ_U64(cg_align_depth(&g_core.groups[0]), 1); /* duplicate not buffered twice */
    ingest1(mkframe(2, 1, 1, 13, T0 + 150 * MS), T0 + 151 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_GAP_PENDING], 1);
    ingest1(mkframe(2, 1, 2, 0, T0 + 200 * MS), T0 + 201 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_RESTART], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_GAP_CONFIRMED], 1);
    cg_core_end_session(&g_core, T0 + 300 * MS, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLIENT_DISCONNECTED], 1);
    cg_core_end_session(&g_core, T0 + 300 * MS, 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLIENT_DISCONNECTED], 1);
}

/* A late IMU value is still needed by a reference in this very batch.
 * Both orders must close the same complete, zero-skew window. */
static void test_drop_reference_order(void)
{
    for (unsigned reverse = 0; reverse < 2u; ++reverse) {
        cg_config_t cfg;
        cg_ingest_result_t r;
        cg_flush_result_t fr;
        cg_frame_wire_t f[3];
        CHECK(load_config_or_die(k_three_sensor_config, &cfg) == 0);
        cfg.overflow_policy = CG_OVERFLOW_DROP_OLDEST;
        collector_reset(&g_col);
        CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
        cg_core_begin_session(&g_core, 1, T0);
        const uint64_t now = T0 + cfg.sources[0].retention_ns + 10 * MS;
        ingest1(mkframe(1, 1, 1, 0, now), now, &r);
        f[reverse] = mkframe(1, 1, 1, 1, T0);
        f[1u-reverse] = mkframe(3, 1, 1, 0, T0);
        f[2] = mkframe(2, 1, 1, 0, T0);
        cg_core_ingest(&g_core, f, 3, now+1u, 2, &r);
        CHECK(r.status == CG_STATUS_OK && r.accepted == 3u);
        cg_core_flush(&g_core, now+2u, &fr);
        CHECK_EQ_U64(g_core.stats.windows_closed, 1);
        CHECK_EQ_U64(g_core.stats.windows_by_status[CG_WSTATUS_OK], 1);
        CHECK_EQ_U64(g_col.by_type[CG_EV_LATE_SAMPLE], 1);
    }
}

int main(void)
{
    RUN(test_drop_reference_order);
    RUN(test_unknown_clock_and_source);
    RUN(test_age_future_and_max_age);
    RUN(test_backpressure_is_atomic);
    RUN(test_drop_oldest_policy);
    RUN(test_duplicate_restart_and_disconnect);
    TEST_MAIN_END("test_core");
}
