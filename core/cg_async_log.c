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

        /* the writer's counters change under the lock only: the producer reads them */
        pthread_mutex_lock(&a->lock);
        a->writes++;
        if (before && after >= before) {
            a->write_ns += after - before;
            if (after - before > a->max_write_ns) a->max_write_ns = after - before;
        } else a->writer_clock_errors++;
        a->busy = 0;
        pthread_cond_broadcast(&a->changed);
    }
    a->exited = 1;
    pthread_cond_broadcast(&a->changed);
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
    pthread_condattr_t attr;
    rc = pthread_condattr_init(&attr);
    if (rc == 0) {
        /* timed waits measure the monotonic clock, never the settable wall clock */
        rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        if (rc == 0) rc = pthread_cond_init(&a->changed, &attr);
        (void)pthread_condattr_destroy(&attr);
    }
    if (rc == 0) {
        rc = pthread_create(&a->thread, NULL, writer, a);
        if (rc == 0) return 0;
        pthread_cond_destroy(&a->changed);
    }
    pthread_mutex_destroy(&a->lock);
    return rc;
}

/* Absolute monotonic deadline for one bounded wait, 0 = no limit. */
static uint64_t deadline_of(const cg_async_log_t *a)
{
    if (a->wait_budget_ns == 0) return 0;
    uint64_t now = stamp();
    return now ? now + a->wait_budget_ns : 1; /* no clock: an already expired deadline */
}

/* Wait with the lock held until *flag == want; 0, or ETIMEDOUT at the deadline. */
static int await_flag(cg_async_log_t *a, const int *flag, int want, uint64_t deadline)
{
    while (*flag != want) {
        if (deadline == 0) {
            pthread_cond_wait(&a->changed, &a->lock);
            continue;
        }
        struct timespec ts;
        ts.tv_sec = (time_t)(deadline / UINT64_C(1000000000));
        ts.tv_nsec = (long)(deadline % UINT64_C(1000000000));
        int rc = pthread_cond_timedwait(&a->changed, &a->lock, &ts);
        if (rc == ETIMEDOUT && *flag != want) return ETIMEDOUT;
        if (rc != 0 && rc != ETIMEDOUT) return rc;
    }
    return 0;
}

static int await_idle(cg_async_log_t *a)
{
    return await_flag(a, &a->busy, 0, deadline_of(a));
}

/* A bounded wait ran out: the writer still owns its page and the streams. */
static int give_up(cg_async_log_t *a, cg_log_t *src)
{
    a->timeouts++;
    a->timed_out = 1;
    if (!src->io_errno) src->io_errno = ETIMEDOUT;
    pthread_mutex_unlock(&a->lock);
    return -1;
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
    int waited = await_idle(a);
    if (a->profile) elapsed(a, start, &a->wait_ns);
    if (waited != 0) return give_up(a, src); /* nothing handed over; src keeps its rows */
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
        waited = await_idle(a);
        if (a->profile) elapsed(a, start, &a->wait_ns);
        if (waited != 0) return give_up(a, src); /* no barrier: the writer may hold the streams */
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
    pthread_cond_broadcast(&a->changed);
    if (await_flag(a, &a->exited, 1, deadline_of(a)) != 0) {
        /* The writer is stuck in I/O. Joining could block for ever and cancelling it inside
         * stdio is unsafe: leave it detached and keep the object and the streams alive. */
        a->timeouts++;
        a->timed_out = 1;
        if (!src->io_errno) src->io_errno = ETIMEDOUT;
        pthread_mutex_unlock(&a->lock);
        (void)pthread_detach(a->thread);
        return CG_ASYNC_HUNG;
    }
    pthread_mutex_unlock(&a->lock);
    if (pthread_join(a->thread, NULL) != 0) return -1;
    src->ev_written += a->page.ev_written;
    src->b_written += a->page.b_written;
    src->w_written += a->page.w_written;
    pthread_cond_destroy(&a->changed);
    pthread_mutex_destroy(&a->lock);
    return rc;
}
