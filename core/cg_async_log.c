#include "cg_async_log.h"
#include <errno.h>
#include <string.h>
#include <time.h>

static uint64_t stamp(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static void *writer(void *arg)
{
    cg_async_log_t *a = arg;
    pthread_mutex_lock(&a->lock);
    for (;;) {
        while (!a->busy && !a->stopping) pthread_cond_wait(&a->changed, &a->lock);
        if (a->stopping) break;
        pthread_mutex_unlock(&a->lock);

        uint64_t before = stamp();
        (void)cg_log_drain(&a->page);
        uint64_t after = stamp();
        a->writes++;
        if (before && after >= before) {
            a->write_ns += after - before;
            if (after - before > a->max_write_ns) a->max_write_ns = after - before;
        } else a->clock_errors++;

        pthread_mutex_lock(&a->lock);
        a->busy = 0;
        pthread_cond_broadcast(&a->changed);
    }
    pthread_mutex_unlock(&a->lock);
    return NULL;
}

int cg_async_start(cg_async_log_t *a, const cg_log_t *src)
{
    memset(a, 0, sizeof(*a));
    a->page.events_fp = src->events_fp;
    a->page.batches_fp = src->batches_fp;
    a->page.windows_fp = src->windows_fp;
    memcpy(a->page.run_id, src->run_id, sizeof(src->run_id));
    int rc = pthread_mutex_init(&a->lock, NULL);
    if (rc != 0) return rc;
    rc = pthread_cond_init(&a->changed, NULL);
    if (rc == 0) {
        rc = pthread_create(&a->thread, NULL, writer, a);
        if (rc == 0) return 0;
        pthread_cond_destroy(&a->changed);
    }
    pthread_mutex_destroy(&a->lock);
    return rc;
}

static void await_idle(cg_async_log_t *a)
{
    while (a->busy) pthread_cond_wait(&a->changed, &a->lock);
}

int cg_async_accumulate(cg_async_log_t *a, cg_log_t *src)
{
    /* Producer-owned fields only. Never skip a loss or a known failure. */
    if (src->ev_count >= 128 || src->b_count >= 16 || src->w_count >= 8 ||
        src->ev_dropped || src->b_dropped || src->w_dropped || src->io_errno)
        return cg_async_submit(a, src, 0);
    a->coalesced++;
    return 0;
}

static void elapsed(cg_async_log_t *a, uint64_t start, uint64_t *total)
{
    uint64_t end = stamp();
    if (start && end >= start) *total += end - start;
    else a->clock_errors++; /* caller owns lock or worker is idle */
}

int cg_async_submit(cg_async_log_t *a, cg_log_t *src, int barrier)
{
    cg_log_t *p = &a->page;
    if (src->ev_count > a->peak_events) a->peak_events = src->ev_count;
    if (src->b_count > a->peak_batches) a->peak_batches = src->b_count;
    if (src->w_count > a->peak_windows) a->peak_windows = src->w_count;
    int loss = src->ev_dropped || src->b_dropped || src->w_dropped;
    pthread_mutex_lock(&a->lock);
    if (a->busy && !barrier && !loss && src->ev_count < CG_LOG_EVENT_CAPACITY / 2 &&
        src->b_count < CG_LOG_BATCH_CAPACITY / 2 && src->w_count < CG_LOG_WINDOW_CAPACITY / 2) {
        a->deferred++;
        pthread_mutex_unlock(&a->lock);
        return 0;
    }
    uint64_t start = a->profile ? stamp() : 0;
    if (a->busy) a->waits++;
    await_idle(a);
    if (a->profile) elapsed(a, start, &a->wait_ns);
    if (p->io_errno && !src->io_errno) src->io_errno = p->io_errno;
    /* Producer heads stay at zero: it only appends. Reuse worker arrays
     * only after its last complete drain, including on the I/O error path. */
    if (src->ev_count || src->b_count || src->w_count) {
        p->ev_head = p->b_head = p->w_head = 0;
        p->ev_count = src->ev_count;
        p->b_count = src->b_count;
        p->w_count = src->w_count;
        if (a->profile) start = stamp();
        memcpy(p->events, src->events, p->ev_count * sizeof(p->events[0]));
        memcpy(p->batches, src->batches, p->b_count * sizeof(p->batches[0]));
        memcpy(p->windows, src->windows, p->w_count * sizeof(p->windows[0]));
        if (a->profile) elapsed(a, start, &a->copy_ns);
        src->ev_count = src->b_count = src->w_count = 0;
        a->busy = 1;
        pthread_cond_signal(&a->changed);
    }
    if (barrier || loss) {
        if (a->profile) start = stamp();
        await_idle(a);
        if (a->profile) elapsed(a, start, &a->wait_ns);
    }
    if (!a->busy && p->io_errno && !src->io_errno) src->io_errno = p->io_errno;
    pthread_mutex_unlock(&a->lock);
    if (barrier) {
        if (a->profile) start = stamp();
        (void)cg_log_barrier(src);
        if (a->profile) elapsed(a, start, &a->flush_ns);
    }
    return loss || src->io_errno ? -1 : 0;
}

int cg_async_stop(cg_async_log_t *a, cg_log_t *src)
{
    int rc = cg_async_submit(a, src, 1);
    pthread_mutex_lock(&a->lock);
    a->stopping = 1;
    pthread_cond_signal(&a->changed);
    pthread_mutex_unlock(&a->lock);
    if (pthread_join(a->thread, NULL) != 0) return -1;
    src->ev_written += a->page.ev_written;
    src->b_written += a->page.b_written;
    src->w_written += a->page.w_written;
    pthread_cond_destroy(&a->changed);
    pthread_mutex_destroy(&a->lock);
    return rc;
}
