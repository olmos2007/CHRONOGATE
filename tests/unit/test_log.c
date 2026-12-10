/* Logging limits (Swiss-clock P0-08, T38): a full RAM ring loses records visibly and the run is
 * never COMPLETE; drain durations are measured against a budget. */
#include <stdio.h>
#include <string.h>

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
    TEST_MAIN_END("test_log");
}
