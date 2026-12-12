/* Run status rules (P0-05/P0-06), JSON writer and tick-lag bookkeeping (P0-04). */
#include <stdio.h>
#include <string.h>

#include "cg_summary.h"
#include "cg_test.h"
#include "cg_sha256.h"

static int has(const cg_reasons_t *r, const char *reason)
{
    for (size_t i = 0; i < r->n; ++i) if (strcmp(r->items[i], reason) == 0) return 1;
    return 0;
}

static void test_server_status(void)
{
    cg_server_summary_t s;
    cg_reasons_t r;
    memset(&s, 0, sizeof(s));
    s.stop_reason = "signal";
    s.log_close_ok = 1;
    s.timer_ok = 1;
    s.sessions = 1;
    CHECK(strcmp(cg_server_status(&s, &r), "COMPLETE") == 0);
    s.io_errno = 28;
    CHECK(strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0 && has(&r, "log_io_error"));
    s.io_errno = 0;
    s.log_events_dropped = 1;
    CHECK(strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0 && has(&r, "log_records_dropped"));
    s.log_events_dropped = 0;
    s.reply_errors = 2;
    CHECK(has(&r, "log_records_dropped") && strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0 && has(&r, "reply_errors"));
    s.reply_errors = 0;
    s.timer_ok = 0;
    CHECK(strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0 && has(&r, "timer_unavailable"));
    s.timer_ok = 1;
    s.stop_reason = "receive_error";
    CHECK(strcmp(cg_server_status(&s, &r), "INCOMPLETE") == 0 && has(&r, "abnormal_stop"));
}

static void test_client_status(void)
{
    cg_client_summary_t c;
    cg_reasons_t r;
    memset(&c, 0, sizeof(c));
    c.connected = 1; c.hello_ok = 1; c.flush_ok = 1; c.flush_logs_drained = 1; c.stats_ok = 1; c.ipc_log_ok = 1;
    c.frames_planned = 10; c.frames_sent = 10; c.frames_accepted = 9; c.frames_rejected = 1;
    CHECK(strcmp(cg_client_status(&c, &r), "COMPLETE") == 0);
    c.frames_rejected = 0;
    CHECK(strcmp(cg_client_status(&c, &r), "INCOMPLETE") == 0 && has(&r, "ack_count_mismatch"));
    c.frames_rejected = 1;
    c.flush_logs_drained = 0;
    CHECK(strcmp(cg_client_status(&c, &r), "INCOMPLETE") == 0 && has(&r, "server_logs_not_drained"));
    c.flush_logs_drained = 1;
    c.ipc_timeouts = 1;
    CHECK(strcmp(cg_client_status(&c, &r), "INCOMPLETE") == 0);
    c.ipc_timeouts = 0;
    c.interrupted = 1;
    CHECK(strcmp(cg_client_status(&c, &r), "INTERRUPTED") == 0);
    c.interrupted = 0;
    c.deadline_exceeded = 1;
    CHECK(strcmp(cg_client_status(&c, &r), "TIMEOUT") == 0);
    c.deadline_exceeded = 0;
    c.hello_ok = 0;
    CHECK(strcmp(cg_client_status(&c, &r), "ERROR") == 0);
    /* P0-06 / T29: a clock or sleep failure voids the run, it is never COMPLETE */
    {
        cg_client_summary_t c2 = c;
        cg_reasons_t r2;
        c2.hello_ok = 1;
        CHECK(strcmp(cg_client_status(&c2, &r2), "COMPLETE") == 0);
        c2.clock_errors = 1;
        CHECK(strcmp(cg_client_status(&c2, &r2), "ERROR") == 0 && has(&r2, "clock_error"));
    }
}

static void test_json_writer(void)
{
    cg_json_t j;
    const char *items[2] = { "a\"b", "line\nbreak" };
    char path[] = "test_summary_tmp.json";
    char buf[512];
    FILE *fp;
    size_t n;
    cg_json_begin(&j);
    cg_json_str(&j, "run_id", "x\\y");
    cg_json_u64(&j, "n", UINT64_MAX);
    cg_json_bool(&j, "ok", 1);
    cg_json_str_array(&j, "reasons", items, 2);
    cg_json_end(&j);
    CHECK(!j.overflow);
    CHECK(strstr(j.buf, "\"x\\\\y\"") != NULL);
    CHECK(strstr(j.buf, "18446744073709551615") != NULL);
    CHECK(strstr(j.buf, "\"a\\\"b\"") != NULL && strstr(j.buf, "line\\u000abreak") != NULL);
    CHECK(cg_json_write_file(&j, path, 0) == 0);
    fp = fopen(path, "r");
    CHECK(fp != NULL);
    if (fp != NULL) {
        n = fread(buf, 1, sizeof(buf) - 1u, fp);
        buf[n] = '\0';
        fclose(fp);
        CHECK(strcmp(buf, j.buf) == 0);
    }
    remove(path);
    /* overflow is reported, never written truncated */
    cg_json_begin(&j);
    for (int i = 0; i < 2000; ++i) cg_json_str(&j, "k", "0123456789");
    CHECK(j.overflow);
    CHECK(cg_json_write_file(&j, path, 0) != 0);
}

/* manifest sizes came from the padded SHA-256 length before the Swiss-clock fix (2790 -> 2816) */
static void test_sha256_file_size(void)
{
    const char *path = "test_summary_sha.bin";
    char hex[CG_SHA256_HEX];
    uint64_t bytes = 0;
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (fp == NULL) return;
    fputs("abc", fp);
    (void)fclose(fp);
    CHECK(cg_sha256_file(path, hex, &bytes) == 0);
    CHECK_EQ_U64(bytes, 3);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (fp == NULL) return;
    for (int i = 0; i < 2790; ++i) fputc('x', fp);
    (void)fclose(fp);
    CHECK(cg_sha256_file(path, hex, &bytes) == 0);
    CHECK_EQ_U64(bytes, 2790);
    (void)remove(path);
}

static void test_tick_stats(void)
{
    cg_tick_stats_t t;
    memset(&t, 0, sizeof(t));
    cg_tick_stats_update(&t, 1000, 100);
    cg_tick_stats_update(&t, 1100, 100);
    cg_tick_stats_update(&t, 1450, 100); /* 350 > 2 periods: late */
    CHECK_EQ_U64(t.ticks, 3);
    CHECK_EQ_U64(t.interval_max_ns, 350);
    CHECK_EQ_U64(t.late, 1);
}

int main(void)
{
    RUN(test_server_status);
    RUN(test_client_status);
    RUN(test_json_writer);
    RUN(test_tick_stats);
    RUN(test_sha256_file_size);
    TEST_MAIN_END("test_summary");
}
