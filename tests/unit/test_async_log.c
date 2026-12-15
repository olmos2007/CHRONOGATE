/* Exercise actual worker, flush ordering, overflow and latched write failure,
 * and the bounded waits of CG-104 against a writer really blocked in write(2):
 * its events stream is a pipe nobody reads until the test says so. */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "cg_async_log.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static cg_async_log_t writer;
static cg_log_t src;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

/* Reads the pipe until EOF: unblocks the writer. */
static void *reader(void *arg)
{
    int fd = *(int *)arg;
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    return NULL;
}

/* Fill the producer page with n events (rows of ~100 bytes: far more than a pipe holds). */
static void fill_events(cg_log_t *log, unsigned n)
{
    cg_event_t ev = {0};
    for (unsigned i = 0; i < n; i++) { ev.sequence = i; cg_log_event_sink(log, &ev); }
}

/* A blocked writer: the producer gives up within its budget, hands nothing over,
 * latches ETIMEDOUT, and after the writer is unblocked the stop is clean. */
static int bounded_wait_case(void)
{
    static cg_async_log_t a;
    static cg_log_t s;
    int fds[2];
    pthread_t rd;
    CHECK(pipe(fds) == 0);
    memset(&s, 0, sizeof(s));
    s.events_fp = fdopen(fds[1], "w");
    CHECK(s.events_fp != NULL);
    CHECK(cg_async_start(&a, &s) == 0);
    a.wait_budget_ns = 200000000u; /* 200 ms */
    fill_events(&s, 8192);
    CHECK(cg_async_submit(&a, &s, 0) == 0);          /* handed over: the writer blocks in write */
    fill_events(&s, 8192);                           /* half the capacity: must wait for the writer */
    uint64_t t0 = now_ns();
    CHECK(cg_async_submit(&a, &s, 0) == -1);
    uint64_t waited = now_ns() - t0;
    CHECK(waited >= 150000000u && waited < 5000000000u);
    CHECK(a.timed_out && a.timeouts == 1 && s.io_errno == ETIMEDOUT);
    CHECK(s.ev_count == 8192 && !s.ev_dropped);      /* nothing handed over, nothing lost silently */
    CHECK(cg_async_submit(&a, &s, 1) == -1);         /* a barrier cannot succeed either */
    CHECK(a.timeouts == 2);
    CHECK(pthread_create(&rd, NULL, reader, &fds[0]) == 0);
    a.wait_budget_ns = 0;                            /* unblocked: the stop may wait now */
    CHECK(cg_async_stop(&a, &s) == -1);              /* -1, not HUNG: the run stays failed */
    CHECK(a.exited && s.io_errno == ETIMEDOUT);
    CHECK(s.ev_written == 16384);                    /* every row the writer was given got out */
    CHECK(cg_log_close(&s, 0) != 0);                 /* latched ETIMEDOUT: close reports failure */
    CHECK(pthread_join(rd, NULL) == 0);
    close(fds[0]);
    return 0;
}

/* A writer that stays blocked: stop returns CG_ASYNC_HUNG within its budgets and leaves the
 * thread detached; the test then unblocks it and waits until it has left. */
static int hung_stop_case(void)
{
    static cg_async_log_t a;
    static cg_log_t s;
    int fds[2];
    CHECK(pipe(fds) == 0);
    memset(&s, 0, sizeof(s));
    s.events_fp = fdopen(fds[1], "w");
    CHECK(s.events_fp != NULL);
    CHECK(cg_async_start(&a, &s) == 0);
    a.wait_budget_ns = 100000000u; /* 100 ms */
    fill_events(&s, 8192);
    CHECK(cg_async_submit(&a, &s, 0) == 0);
    uint64_t t0 = now_ns();
    CHECK(cg_async_stop(&a, &s) == CG_ASYNC_HUNG);
    uint64_t waited = now_ns() - t0;
    CHECK(waited >= 150000000u && waited < 5000000000u); /* barrier wait + exit wait */
    CHECK(a.timed_out && a.timeouts == 2 && s.io_errno == ETIMEDOUT);
    /* clean up the test process only: drain the pipe so the detached writer can finish */
    pthread_t rd;
    CHECK(pthread_create(&rd, NULL, reader, &fds[0]) == 0);
    for (int i = 0; i < 500; i++) {
        pthread_mutex_lock(&a.lock);
        int gone = a.exited;
        pthread_mutex_unlock(&a.lock);
        if (gone) break;
        struct timespec pause = {0, 10000000};
        nanosleep(&pause, NULL);
    }
    CHECK(a.exited);
    (void)fclose(s.events_fp);
    CHECK(pthread_join(rd, NULL) == 0);
    close(fds[0]);
    return 0;
}

int main(void)
{
    cg_batch_record_t b = {0};
    cg_event_t ev = {0};
    cg_window_record_t w = {0};
    src.events_fp = tmpfile();
    src.batches_fp = tmpfile();
    src.windows_fp = tmpfile();
    CHECK(src.events_fp && src.batches_fp && src.windows_fp);
    strcpy(src.run_id, "async");
    CHECK(cg_async_start(&writer, &src) == 0);
    writer.profile = 1;
    for (unsigned i = 1; i <= 20000; i++) {
        b.batch_id = i;
        cg_log_batch(&src, &b);
        cg_log_event_sink(&src, &ev);
        cg_log_window_sink(&src, &w);
        CHECK(cg_async_accumulate(&writer, &src) == 0);
        if (i == 7) CHECK(src.w_count == 7 && writer.coalesced == 7);
        if (i == 8) CHECK(src.w_count == 0);
        if (i % 31 == 0) CHECK(cg_async_submit(&writer, &src, 0) == 0);
    }
    CHECK(cg_async_submit(&writer, &src, 1) == 0);
    CHECK(ftell(src.windows_fp) > 0 && ftell(src.events_fp) > 0 && ftell(src.batches_fp) > 0);
    CHECK(cg_async_stop(&writer, &src) == 0);
    CHECK(writer.writes < 4000 && writer.copy_ns && writer.flush_ns);
    CHECK(src.b_written == 20000 && src.ev_written == 20000 && src.w_written == 20000);
    CHECK(!src.ev_dropped && !src.w_dropped && !src.b_dropped);
    CHECK(cg_log_close(&src, 0) == 0);

    memset(&src, 0, sizeof(src));
    src.batches_fp = tmpfile();
    CHECK(src.batches_fp && cg_async_start(&writer, &src) == 0);
    for (unsigned i = 0; i < CG_LOG_BATCH_CAPACITY + 3; i++) cg_log_batch(&src, &b);
    CHECK(cg_async_submit(&writer, &src, 1) != 0);
    CHECK(cg_async_stop(&writer, &src) != 0);
    CHECK(src.b_dropped == 3 && src.b_written == CG_LOG_BATCH_CAPACITY);
    CHECK(cg_log_close(&src, 0) == 0);

    memset(&src, 0, sizeof(src));
    CHECK(cg_async_start(&writer, &src) == 0);
    cg_log_event_sink(&src, &ev); /* missing output stream */
    CHECK(cg_async_submit(&writer, &src, 1) != 0);
    CHECK(cg_async_stop(&writer, &src) != 0 && cg_log_failed(&src));
    CHECK(bounded_wait_case() == 0);
    CHECK(hung_stop_case() == 0);
    puts("async logging checks passed");
    return 0;
}
