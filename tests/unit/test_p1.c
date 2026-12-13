/* Regression tests for the audit's P1 findings (time model, lifecycle, bounded windows).
 * Written before the fixes; on the earlier code they do not build (new API/events) or fail. */
#include "cg_test.h"
#include "cg_test_util.h"

static cg_core_t g_core;
static collector_t g_col;

static void init_core(const char *extra, uint64_t session_start)
{
    cg_config_t cfg;
    char text[4096];
    (void)snprintf(text, sizeof(text), "%s%s", k_three_sensor_config, extra);
    CHECK(load_config_or_die(text, &cfg) == 0);
    collector_reset(&g_col);
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    cg_core_begin_session(&g_core, 1, session_start);
}

static void in1(cg_frame_wire_t f, uint64_t arrival, cg_ingest_result_t *r)
{
    cg_core_ingest(&g_core, &f, 1, arrival, 1, r);
}

static cg_frame_wire_t with_unc(cg_frame_wire_t f, uint32_t unc)
{
    f.timestamp_uncertainty_ns = unc;
    return f;
}

static uint32_t count_for(uint32_t type, uint32_t source)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_col.n; ++i) n += g_col.ev[i].type == type && g_col.ev[i].source_id == source;
    return n;
}

/* ---------------- P1-01: never seen / silent / recovered / drained ---------------- */

static void test_never_seen_and_recovered(void)
{
    cg_ingest_result_t r;
    init_core("", T0);
    in1(mkframe(1, 1, 1, 0, T0), T0 + MS, &r);           /* only the IMU talks */
    for (uint64_t t = T0; t <= T0 + 600 * MS; t += 50 * MS) cg_core_tick(&g_core, t);
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_NEVER_SEEN, 2), 1); /* radar: 500 ms after session start */
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_NEVER_SEEN, 4), 1); /* camera */
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_NEVER_SEEN, 1), 0); /* IMU did send */
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_NEVER_SEEN, 3), 0); /* GPS: monitoring disabled */
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_SILENT, 1), 1);     /* IMU went quiet after its frame */
    in1(mkframe(2, 1, 1, 0, T0 + 600 * MS), T0 + 601 * MS, &r);
    in1(mkframe(1, 1, 1, 1, T0 + 610 * MS), T0 + 611 * MS, &r);
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_RECOVERED, 2), 1);
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_RECOVERED, 1), 1);
    for (uint64_t t = T0 + 650 * MS; t <= T0 + 900 * MS; t += 50 * MS) cg_core_tick(&g_core, t);
    CHECK_EQ_U64(count_for(CG_EV_SOURCE_NEVER_SEEN, 2), 1); /* reported once only */
}

static void test_drained_after_flush(void)
{
    cg_ingest_result_t r;
    cg_flush_result_t fr;
    init_core("", T0);
    for (uint32_t s = 1; s <= 4; ++s) in1(mkframe(s, s == 4 ? 9u : 1u, 1, 0, T0), T0 + MS, &r);
    cg_core_flush(&g_core, T0 + 100 * MS, &fr);
    for (uint64_t t = T0 + 100 * MS; t <= T0 + 3000 * MS; t += 50 * MS) cg_core_tick(&g_core, t);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_SILENT], 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_NEVER_SEEN], 0);
}

/* ---------------- P1-02: clock domain must match the source ---------------- */

static void test_domain_mismatch_rejected_before_sequence(void)
{
    cg_ingest_result_t r;
    init_core("", T0);
    in1(mkframe(1, 1, 1, 10, T0), T0 + MS, &r);
    in1(mkframe(1, 77, 1, 11, T0 + 10 * MS), T0 + 11 * MS, &r);
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLOCK_DOMAIN_MISMATCH], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLOCK_DOMAIN_UNKNOWN], 0);
    in1(mkframe(1, 1, 1, 11, T0 + 10 * MS), T0 + 12 * MS, &r); /* sequence state untouched */
    CHECK_EQ_U64(r.accepted, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_GAP_PENDING], 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_DUPLICATE], 0);
}

/* ---------------- P1-03: uncertainty is not hidden by thresholds ---------------- */

static void test_age_uncertainty(void)
{
    cg_ingest_result_t r;
    init_core("[source 5]\nname = OLD\ndomain = 1\nmax_age = 10ms\nsilence_timeout = 0\n", T0);
    in1(with_unc(mkframe(5, 1, 1, 0, T0), 2000000u), T0 + 11 * MS, &r);  /* 11 +/- 2 ms: crosses 10 */
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_UNCERTAIN], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_EXCEEDED], 0);
    in1(with_unc(mkframe(5, 1, 1, 1, T0), 2000000u), T0 + 13 * MS, &r);  /* 13 - 2 > 10: proven */
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_EXCEEDED], 1);
    in1(with_unc(mkframe(5, 1, 1, 2, T0), 2000000u), T0 + 9 * MS, &r);   /* 9 + 2 > 10: uncertain */
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_UNCERTAIN], 2);
    in1(mkframe(5, 1, 1, 3, T0), T0 + 10 * MS, &r);                     /* exactly at the limit, exact */
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_UNCERTAIN], 2);
    CHECK_EQ_U64(g_col.by_type[CG_EV_AGE_EXCEEDED], 1);
}

static void one_window(uint64_t radar_offset, uint32_t radar_unc)
{
    cg_ingest_result_t r;
    const uint64_t t = T0 + 100 * MS;
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, t), t + MS, &r);                                 /* GPS reference */
    in1(mkframe(1, 1, 1, 0, t), t + MS, &r);                                 /* IMU exactly at t */
    in1(with_unc(mkframe(2, 1, 1, 0, t + radar_offset), radar_unc), t + radar_offset + MS, &r);
    in1(mkframe(1, 1, 1, 1, t + 40 * MS), t + 41 * MS, &r);                  /* watermarks pass */
    in1(mkframe(2, 1, 1, 1, t + 80 * MS), t + 81 * MS, &r);
}

static void test_skew_uncertainty(void)
{
    one_window(19 * MS, 2000000u); /* 19 ms nominal, up to 21 ms: crosses the 20 ms limit */
    CHECK_EQ_U64(g_col.by_type[CG_EV_SKEW_UNCERTAIN], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SKEW_EXCEEDED], 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 0);
    one_window(22 * MS, 1000000u); /* at least 21 ms: proven */
    CHECK_EQ_U64(g_col.by_type[CG_EV_SKEW_EXCEEDED], 1);
    one_window(20 * MS, 0u);       /* exactly 20 ms, exact: inside the limit */
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 1);
}

/* S32-04 (V3.3): the upper skew bound is max(h_i - l_j) over DIFFERENT samples i != j.
 * GPS and RADAR exact at t, IMU at t +/- 15 ms. The true skew is at most 15 ms <= 20 ms for every
 * admissible true time, so the window is OK. The V3.2 bound max(h) - min(l) = 30 ms compared the IMU
 * interval with itself and reported SKEW_UNCERTAIN. */
static void test_skew_upper_bound_excludes_self_pairs(void)
{
    cg_ingest_result_t r;
    const uint64_t t = T0 + 100 * MS;
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, t), t + MS, &r);
    in1(with_unc(mkframe(1, 1, 1, 0, t), 15000000u), t + MS, &r);
    in1(mkframe(2, 1, 1, 0, t), t + MS, &r);
    in1(mkframe(1, 1, 1, 1, t + 40 * MS), t + 41 * MS, &r);
    in1(mkframe(2, 1, 1, 1, t + 80 * MS), t + 81 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SKEW_UNCERTAIN], 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 1);
    for (uint32_t i = 0; i < g_col.n; ++i) {
        if (g_col.ev[i].type == CG_EV_ALIGN_OK) {
            CHECK_EQ_U64(g_col.ev[i].value, 0);                 /* nominal skew */
            CHECK_EQ_U64(g_col.ev[i].uncertainty_ns, 15000000); /* upper - nominal */
        }
    }
    /* Same configuration with the IMU interval 25 ms wide: the upper bound 25 ms straddles 20 ms. */
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, t), t + MS, &r);
    in1(with_unc(mkframe(1, 1, 1, 0, t), 25000000u), t + MS, &r);
    in1(mkframe(2, 1, 1, 0, t), t + MS, &r);
    in1(mkframe(1, 1, 1, 1, t + 40 * MS), t + 41 * MS, &r);
    in1(mkframe(2, 1, 1, 1, t + 80 * MS), t + 81 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SKEW_UNCERTAIN], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_ALIGN_OK], 0);
}

/* ---------------- P1-04: epochs, stale boots, forced closure ---------------- */

static void test_member_restart_purges_old_epoch(void)
{
    cg_ingest_result_t r;
    const uint64_t t = T0 + 100 * MS;
    init_core("", T0);
    in1(mkframe(2, 1, 1, 0, t - 20 * MS), t - 19 * MS, &r);
    in1(mkframe(3, 1, 1, 0, t), t + MS, &r);              /* window at t pending */
    in1(mkframe(2, 1, 2, 0, t + 5 * MS), t + 6 * MS, &r); /* radar rebooted */
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_RESTART], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_WINDOW_ABORTED], 1);
    CHECK_EQ_U64(g_core.groups[0].pending_count, 0);
    CHECK_EQ_U64(g_core.groups[0].members[1].count, 1);  /* only the new-epoch sample */
}

static void test_reference_restart_aborts_windows(void)
{
    cg_ingest_result_t r;
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 101 * MS, &r);
    in1(mkframe(3, 1, 2, 0, T0 + 200 * MS), T0 + 201 * MS, &r);
    CHECK_EQ_U64(g_col.by_type[CG_EV_WINDOW_ABORTED], 1);
    CHECK_EQ_U64(g_core.groups[0].pending_count, 1);
    CHECK(g_core.groups[0].pending[0].ref_boot_id == 2u);
}

static void test_old_boot_packet_is_stale_epoch(void)
{
    cg_ingest_result_t r;
    init_core("", T0);
    in1(mkframe(2, 1, 1, 5, T0), T0 + MS, &r);
    in1(mkframe(2, 1, 2, 0, T0 + 50 * MS), T0 + 51 * MS, &r);
    in1(mkframe(2, 1, 1, 6, T0 + 52 * MS), T0 + 53 * MS, &r); /* late packet of the old boot */
    CHECK_EQ_U64(g_col.by_type[CG_EV_STALE_EPOCH], 1);
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_RESTART], 1);
    in1(mkframe(2, 1, 2, 1, T0 + 100 * MS), T0 + 101 * MS, &r); /* the new epoch continues */
    CHECK_EQ_U64(g_col.by_type[CG_EV_SOURCE_RESTART], 1);
    CHECK_EQ_U64(g_col.by_type[CG_EV_GAP_PENDING], 0);
}

static void test_flush_is_not_timeout(void)
{
    cg_ingest_result_t r;
    cg_flush_result_t fr;
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 101 * MS, &r);
    cg_core_flush(&g_core, T0 + 102 * MS, &fr);
    CHECK_EQ_U64(fr.windows_closed, 1);
    CHECK_EQ_U64(fr.windows_timed_out, 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_WINDOW_TIMEOUT], 0);
    CHECK_EQ_U64(g_col.by_type[CG_EV_MEMBER_NOT_READY], 2); /* IMU and radar, close reason FLUSH */
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_FLUSH], 1);
}

/* ---------------- P1-05: precise backpressure, bounded windows ---------------- */

static void test_duplicates_do_not_need_slots(void)
{
    cg_ingest_result_t r;
    cg_frame_wire_t batch[CG_MAX_BATCH];
    init_core("", T0);
    g_core.groups[0].members[0].retention_ns = UINT64_MAX;
    for (uint64_t s = 0; s < CG_SOURCE_BUFFER_CAPACITY - 1u; ++s) in1(mkframe(1, 1, 1, s, T0 + s * MS), T0 + s * MS + 1u, &r);
    CHECK_EQ_U64(cg_align_free_slots(&g_core.groups[0], 0), 1);
    for (uint32_t i = 0; i < CG_MAX_BATCH; ++i) batch[i] = mkframe(1, 1, 1, 200u + i % 4u, T0 + (200u + i % 4u) * MS); /* duplicates */
    batch[CG_MAX_BATCH - 1u] = mkframe(1, 1, 1, CG_SOURCE_BUFFER_CAPACITY - 1u, T0 + 300 * MS);          /* one new */
    cg_core_ingest(&g_core, batch, CG_MAX_BATCH, T0 + 301 * MS, 2, &r);
    CHECK(r.status == CG_STATUS_OK);
    CHECK_EQ_U64(r.accepted, CG_MAX_BATCH);
}

static void fill_windows(cg_ingest_result_t *r)
{
    for (uint64_t k = 0; k < CG_MAX_PENDING_WINDOWS; ++k) in1(mkframe(3, 1, 1, k, T0 + k * MS), T0 + k * MS + 1u, r);
}

static void test_pending_window_overflow(void)
{
    cg_ingest_result_t r;
    init_core("", T0);
    fill_windows(&r);
    CHECK_EQ_U64(g_core.groups[0].pending_count, CG_MAX_PENDING_WINDOWS);
    in1(mkframe(3, 1, 1, CG_MAX_PENDING_WINDOWS, T0 + 40 * MS), T0 + 41 * MS, &r);
    CHECK(r.status == CG_STATUS_BUSY);                       /* backpressure: nothing changed */
    CHECK_EQ_U64(r.pending_windows, CG_MAX_PENDING_WINDOWS);
    CHECK_EQ_U64(g_core.sources[2].seq.high_water, CG_MAX_PENDING_WINDOWS - 1u);
    CHECK_EQ_U64(g_col.by_type[CG_EV_QUEUE_OVERFLOW], 0);

    init_core("", T0);
    g_core.cfg.overflow_policy = CG_OVERFLOW_DROP_OLDEST;
    fill_windows(&r);
    in1(mkframe(3, 1, 1, CG_MAX_PENDING_WINDOWS, T0 + 40 * MS), T0 + 41 * MS, &r);
    CHECK(r.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_col.by_type[CG_EV_QUEUE_OVERFLOW], 1);
    CHECK_EQ_U64(g_core.groups[0].pending_count, CG_MAX_PENDING_WINDOWS);
    CHECK_EQ_U64(g_col.by_type[CG_EV_WINDOW_TIMEOUT], 0);    /* overflow is not a timeout */
}

/* T05 (P0-04): a reference arrives, then nothing at all; the window must close by timeout within
 * one tick period of its deadline, driven only by ticks. */
static void test_timeout_without_traffic(void)
{
    cg_ingest_result_t r;
    const uint64_t tick = 50 * MS;
    const uint64_t created = T0 + 101 * MS;
    const cg_event_t *e;
    init_core("", T0);
    in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), created, &r);
    for (uint64_t t = T0; t <= T0 + 1000 * MS; t += tick) cg_core_tick(&g_core, t);
    e = collector_find(&g_col, CG_EV_ALIGN_INCOMPLETE, 3, T0 + 100 * MS);
    CHECK(e != NULL);
    if (e != NULL) CHECK(e->arrival_ns >= created + 300 * MS && e->arrival_ns <= created + 300 * MS + tick);
    CHECK_EQ_U64(g_col.by_type[CG_EV_WINDOW_TIMEOUT], 2);
}

int main(void)
{
    RUN(test_never_seen_and_recovered);
    RUN(test_drained_after_flush);
    RUN(test_domain_mismatch_rejected_before_sequence);
    RUN(test_age_uncertainty);
    RUN(test_skew_uncertainty);
    RUN(test_skew_upper_bound_excludes_self_pairs);
    RUN(test_member_restart_purges_old_epoch);
    RUN(test_reference_restart_aborts_windows);
    RUN(test_old_boot_packet_is_stale_epoch);
    RUN(test_flush_is_not_timeout);
    RUN(test_duplicates_do_not_need_slots);
    RUN(test_pending_window_overflow);
    RUN(test_timeout_without_traffic);
    TEST_MAIN_END("test_p1");
}
