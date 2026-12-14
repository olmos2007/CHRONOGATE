/* Logging limits (Swiss-clock P0-08, T38): a full RAM ring loses records visibly and the run is
 * never COMPLETE; drain durations are measured against a budget. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cg_core.h"
#include "cg_log.h"
#include "cg_runio.h"
#include "cg_summary.h"
#include "cg_test.h"

static cg_log_t g_log;

static int has(const cg_reasons_t *r, const char *s)
{
    for (size_t i = 0; i < r->n; ++i) if (strcmp(r->items[i], s) == 0) return 1;
    return 0;
}

static void test_ring_overflow_is_visible(void)
{
    const char *dir = "test_log_tmp";
    char err[160];
    cg_event_t ev;
    cg_window_record_t w;
    cg_server_summary_t s;
    cg_core_stats_t st;
    cg_reasons_t r;
    CHECK(cg_prepare_run_dir(dir, 1, err, sizeof(err)) == 0);
    CHECK(cg_log_open(&g_log, dir, "logtest") == 0);
    memset(&ev, 0, sizeof(ev));
    ev.type = CG_EV_ACCEPT;
    for (uint32_t i = 0; i < CG_LOG_EVENT_CAPACITY + 10u; ++i) cg_log_event_sink(&g_log, &ev);
    memset(&w, 0, sizeof(w));
    w.window_id = 1;
    for (uint32_t i = 0; i < CG_LOG_WINDOW_CAPACITY + 3u; ++i) cg_log_window_sink(&g_log, &w);
    CHECK_EQ_U64(g_log.ev_dropped, 10);
    CHECK_EQ_U64(g_log.w_dropped, 3);
    CHECK(cg_log_close(&g_log, 0) == 0);
    CHECK_EQ_U64(g_log.ev_written, CG_LOG_EVENT_CAPACITY);
    CHECK_EQ_U64(g_log.w_written, CG_LOG_WINDOW_CAPACITY);

    memset(&s, 0, sizeof(s));
    memset(&st, 0, sizeof(st));
    st.windows_closed = CG_LOG_WINDOW_CAPACITY + 3u;
    st.windows_by_status[CG_WSTATUS_OK] = st.windows_closed;
    st.windows_by_reason[CG_CLOSE_READY] = st.windows_closed;
    s.stop_reason = "end_of_run";
    s.log_close_ok = 1;
    s.timer_ok = 1;
    s.sessions = 1;
    cg_server_summary_from_counters(&s, &st, &g_log);
    CHECK(strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0);
    CHECK(has(&r, "log_records_dropped"));
    CHECK(!has(&r, "window_ledger_mismatch"));   /* written + dropped == closed */
    for (const char *f = "events.csv"; f != NULL; f = strcmp(f, "events.csv") == 0 ? "batches.csv" :
                                                     strcmp(f, "batches.csv") == 0 ? "windows.csv" : NULL) {
        char path[128];
        (void)snprintf(path, sizeof(path), "%s/%s", dir, f);
        (void)remove(path);
    }
    (void)remove(dir);
}

/* The former fprintf formats of the three CSV rows, kept here as the reference. */
static void ref_event_row(FILE *fp, const char *run_id, const cg_event_t *e)
{
    char capture[24] = "";
    char age[24] = "";
    char ref[24] = "";
    char wid[24] = "";
    const char *reason = "";
    if (e->map_valid) (void)snprintf(capture, sizeof(capture), "%" PRIu64, e->capture_ns);
    if (e->age_ns != CG_AGE_UNKNOWN) (void)snprintf(age, sizeof(age), "%" PRId64, e->age_ns);
    if (e->group_id != 0u && e->ref_ns != 0u) (void)snprintf(ref, sizeof(ref), "%" PRIu64, e->ref_ns);
    if (e->window_id != 0u) {
        (void)snprintf(wid, sizeof(wid), "%" PRIu64, e->window_id);
        reason = cg_close_reason_name(e->close_reason);
    }
    (void)fprintf(fp, "%s,%" PRIu64 ",%" PRIu64 ",%s,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64
                      ",%" PRIu64 ",%s,%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%s,%s,%" PRIu64 ",%s,%s\n",
                  run_id, e->session_id, e->batch_id, cg_event_name(e->type), e->source_id, e->group_id,
                  e->clock_domain_id, e->boot_id, e->sequence, e->capture_raw, capture, e->arrival_ns,
                  e->map_valid, e->uncertainty_ns, age, ref, e->value, wid, reason);
}

static void ref_window_row(FILE *fp, const char *run_id, const cg_window_record_t *w)
{
    char skew[3][24] = { "", "", "" };
    if (w->skew_valid) {
        (void)snprintf(skew[0], sizeof(skew[0]), "%" PRIu64, w->skew_ns);
        (void)snprintf(skew[1], sizeof(skew[1]), "%" PRIu64, w->skew_lower_ns);
        (void)snprintf(skew[2], sizeof(skew[2]), "%" PRIu64, w->skew_upper_ns);
    }
    (void)fprintf(fp, "%s,%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                      ",%" PRIu64 ",%s,%s,%" PRIu32 ",%" PRIu32 ",%s,%s,%s,%" PRIu32 ",%s,%s,%" PRIu32 "\n",
                  run_id, w->session_id, w->group_id, w->window_id, w->ref_source, w->ref_ns, w->ref_sequence,
                  w->ref_boot_id, w->created_arrival_ns, w->closed_arrival_ns, cg_window_status_name(w->status),
                  cg_close_reason_name(w->close_reason), w->members, w->matched, skew[0], skew[1], skew[2],
                  w->pressure, cg_evidence_name(w->evidence), cg_verdict_name(w->verdict), w->evidence_flags);
}

static void ref_batch_row(FILE *fp, const char *run_id, const cg_batch_record_t *b)
{
    (void)fprintf(fp, "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32
                      ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
                  run_id, b->session_id, b->batch_id, b->request_id, b->attempt, b->frames, b->accepted, b->rejected,
                  b->status, b->arrival_ns, b->core_ns, b->handler_ns, b->queue_depth, b->queue_capacity,
                  b->pending_windows, b->pending_capacity);
}

static uint64_t g_rng = 0x9e3779b97f4a7c15u;

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* xorshift64*, with extreme values (0, 1, 9, 10, the 32- and 64-bit limits) a quarter of the time */
static uint64_t rnd64(void)
{
    static const uint64_t edge[] = { 0u, 1u, 9u, 10u, 99u, 100u, UINT32_MAX, (uint64_t)UINT32_MAX + 1u,
                                     (uint64_t)INT64_MAX, (uint64_t)INT64_MAX + 1u, UINT64_MAX - 1u, UINT64_MAX };
    uint64_t x;
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    x = g_rng * 2685821657736338717u;
    if ((x & 3u) == 0u) return edge[(x >> 8) % (sizeof(edge) / sizeof(edge[0]))];
    return x >> ((x >> 2) & 63u); /* every magnitude, not just 19- and 20-digit numbers */
}

static uint32_t rnd32(void) { return (uint32_t)rnd64(); }

/* Both writers into one temporary file each; the bytes must be identical. */
static int same_bytes(FILE *a, FILE *b)
{
    static unsigned char ba[65536], bb[65536];
    size_t na, nb;
    rewind(a);
    rewind(b);
    do {
        na = fread(ba, 1u, sizeof(ba), a);
        nb = fread(bb, 1u, sizeof(bb), b);
        if (na != nb || memcmp(ba, bb, na) != 0) return 0;
    } while (na == sizeof(ba));
    return 1;
}

static void test_row_format_matches_printf(void)
{
    static const char *const run_ids[] = { "", "r", "vibration", "a_run_id_of_sixty_three_characters_0123456789abcdef0123456789ab" };
    FILE *mine = tmpfile();
    FILE *ref = tmpfile();
    uint32_t rows = 0u;
    uint64_t t, t_mine = 0u, t_ref = 0u;
    int rc;
    CHECK(mine != NULL && ref != NULL);
    if (mine == NULL || ref == NULL) return;
    (void)setvbuf(mine, NULL, _IOFBF, 256u * 1024u); /* the monitor's stdio buffer (cg_log.c) */
    (void)setvbuf(ref, NULL, _IOFBF, 256u * 1024u);
    for (uint32_t i = 0; i < 10000u; ++i) {
        const char *run_id = run_ids[i % 4u];
        cg_event_t e;
        cg_window_record_t w;
        cg_batch_record_t b;
        memset(&e, 0, sizeof(e));
        e.type = rnd32() % ((uint32_t)CG_EV_COUNT + 2u); /* the unknown names too */
        e.source_id = rnd32();
        e.group_id = (i & 1u) ? rnd32() : 0u;
        e.clock_domain_id = rnd32();
        e.session_id = rnd64();
        e.batch_id = rnd64();
        e.boot_id = rnd64();
        e.sequence = rnd64();
        e.capture_raw = rnd64();
        e.capture_ns = rnd64();
        e.arrival_ns = rnd64();
        e.age_ns = (i % 5u == 0u) ? CG_AGE_UNKNOWN : (int64_t)rnd64();
        e.ref_ns = (i % 3u == 0u) ? 0u : rnd64();
        e.value = rnd64();
        e.map_valid = (i % 7u == 0u) ? rnd32() : (i & 2u) >> 1;
        e.uncertainty_ns = rnd32();
        e.window_id = (i % 4u == 1u) ? 0u : rnd64();
        e.close_reason = rnd32() % ((uint32_t)CG_CLOSE_COUNT + 2u);
        t = now_ns();
        rc = cg_log_write_event_row(mine, run_id, &e);
        t_mine += now_ns() - t;
        CHECK(rc == 0);
        t = now_ns();
        ref_event_row(ref, run_id, &e);
        t_ref += now_ns() - t;

        memset(&w, 0, sizeof(w));
        w.session_id = rnd64();
        w.window_id = rnd64();
        w.group_id = rnd32();
        w.ref_source = rnd32();
        w.ref_ns = rnd64();
        w.ref_sequence = rnd64();
        w.ref_boot_id = rnd64();
        w.created_arrival_ns = rnd64();
        w.closed_arrival_ns = rnd64();
        w.status = rnd32() % ((uint32_t)CG_WSTATUS_COUNT + 2u);
        w.close_reason = rnd32() % ((uint32_t)CG_CLOSE_COUNT + 2u);
        w.members = rnd32();
        w.matched = rnd32();
        w.skew_valid = (i % 3u == 0u) ? 0u : rnd32() | 1u;
        w.pressure = rnd32();
        w.skew_ns = rnd64();
        w.skew_lower_ns = rnd64();
        w.skew_upper_ns = rnd64();
        w.evidence = rnd32() % ((uint32_t)CG_EVIDENCE_COUNT + 2u);
        w.verdict = rnd32() % ((uint32_t)CG_VERDICT_COUNT + 2u);
        w.evidence_flags = rnd32();
        t = now_ns();
        rc = cg_log_write_window_row(mine, run_id, &w);
        t_mine += now_ns() - t;
        CHECK(rc == 0);
        t = now_ns();
        ref_window_row(ref, run_id, &w);
        t_ref += now_ns() - t;

        memset(&b, 0, sizeof(b));
        b.batch_id = rnd64();
        b.session_id = rnd64();
        b.request_id = rnd64();
        b.attempt = rnd32();
        b.arrival_ns = rnd64();
        b.core_ns = rnd64();
        b.handler_ns = rnd64();
        b.frames = rnd32();
        b.accepted = rnd32();
        b.rejected = rnd32();
        b.status = rnd32();
        b.queue_depth = rnd32();
        b.queue_capacity = rnd32();
        b.pending_windows = rnd32();
        b.pending_capacity = rnd32();
        t = now_ns();
        rc = cg_log_write_batch_row(mine, run_id, &b);
        t_mine += now_ns() - t;
        CHECK(rc == 0);
        t = now_ns();
        ref_batch_row(ref, run_id, &b);
        t_ref += now_ns() - t;
        rows += 3u;
    }
    CHECK(fflush(mine) == 0 && fflush(ref) == 0);
    CHECK(ftell(mine) == ftell(ref));
    CHECK(same_bytes(mine, ref));
    CHECK_EQ_U64(rows, 30000u);
    /* information only (no check): the cost of one row, both writers in the same process */
    printf("test_log: %u rows: appender %.2f us per row, fprintf %.2f us per row\n", (unsigned)rows,
           (double)t_mine / rows / 1e3, (double)t_ref / rows / 1e3);
    (void)fclose(mine);
    (void)fclose(ref);
}

/* A run id longer than the log keeps (CG_RUN_ID_MAX) can only reach the writer from outside the
 * log; a row that does not fit is refused whole with EOVERFLOW, never cut. */
static void test_row_overflow_is_refused(void)
{
    static char long_id[1100];
    cg_event_t e;
    FILE *fp = tmpfile();
    CHECK(fp != NULL);
    if (fp == NULL) return;
    memset(long_id, 'x', sizeof(long_id) - 1u);
    long_id[sizeof(long_id) - 1u] = '\0';
    memset(&e, 0, sizeof(e));
    errno = 0;
    CHECK(cg_log_write_event_row(fp, long_id, &e) == -1);
    CHECK(errno == EOVERFLOW);
    CHECK(fflush(fp) == 0);
    CHECK(ftell(fp) == 0);
    (void)fclose(fp);
}

static void test_drain_budget_accounting(void)
{
    cg_server_summary_t s;
    memset(&s, 0, sizeof(s));
    s.drain_budget_ns = 5000000u;
    cg_drain_stats_update(&s, 5000u);        /* 5 us   */
    cg_drain_stats_update(&s, 50000u);       /* 50 us  */
    cg_drain_stats_update(&s, 5000000u);     /* 5 ms: at the budget, not over */
    cg_drain_stats_update(&s, 5000001u);     /* over  */
    cg_drain_stats_update(&s, 500000000u);   /* 0.5 s */
    CHECK_EQ_U64(s.drain_count, 5);
    CHECK_EQ_U64(s.drain_over_budget, 2);
    CHECK_EQ_U64(s.drain_ns_max, 500000000u);
    CHECK_EQ_U64(s.drain_hist[0], 1);
    CHECK_EQ_U64(s.drain_hist[1], 1);
    CHECK_EQ_U64(s.drain_hist[3], 2);
    CHECK_EQ_U64(s.drain_hist[5], 1);
}

int main(void)
{
    RUN(test_ring_overflow_is_visible);
    RUN(test_drain_budget_accounting);
    RUN(test_row_format_matches_printf);
    RUN(test_row_overflow_is_refused);
    TEST_MAIN_END("test_log");
}
