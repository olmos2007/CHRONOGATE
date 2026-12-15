/* One producer, one writer. Allocate the whole object before admission.
 * The producer page must be a freshly opened cg_log_t. Until stop, only
 * append to it; do not directly drain, inspect the streams or close them.
 *
 * Bounded waits (CG-104): with wait_budget_ns > 0 the producer never waits for
 * the writer longer than that per wait. A wait that runs out latches
 * timed_out and io_errno = ETIMEDOUT in the producer page (the run cannot be
 * COMPLETE), hands nothing over and skips the stream barrier: the writer may
 * still own its page and the streams. cg_async_stop then returns
 * CG_ASYNC_HUNG if the writer has not finished within the budget: the thread
 * is detached and the object, its page and the streams must be left alone
 * (not freed, not closed) until the process exits with _exit(). */
#ifndef CG_ASYNC_LOG_H
#define CG_ASYNC_LOG_H
#include <pthread.h>
#include "cg_log.h"

typedef struct {
    cg_log_t page;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int busy, stopping, profile;
    int exited, timed_out;      /* writer left its loop; a bounded wait ran out (sticky) */
    uint64_t wait_budget_ns;    /* 0 = wait without limit (the former behaviour) */
    uint64_t timeouts;
    uint64_t wait_ns, copy_ns, flush_ns, coalesced;
    uint64_t writes, write_ns, max_write_ns, deferred, waits;
    uint64_t clock_errors;        /* producer side only */
    uint64_t writer_clock_errors; /* writer side, under the lock */
    uint64_t peak_events, peak_batches, peak_windows;
} cg_async_log_t;

int cg_async_start(cg_async_log_t *a, const cg_log_t *src);
int cg_async_submit(cg_async_log_t *a, cg_log_t *src, int barrier);
/* Use between ticks only. Call cg_async_submit on ticks and barriers. */
int cg_async_accumulate(cg_async_log_t *a, cg_log_t *src);
#define CG_ASYNC_HUNG (-2)
int cg_async_stop(cg_async_log_t *a, cg_log_t *src);
#endif
