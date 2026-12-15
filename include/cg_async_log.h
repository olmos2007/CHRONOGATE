/* One producer, one writer. Allocate the whole object before admission.
 * The producer page must be a freshly opened cg_log_t. Until stop, only
 * append to it; do not directly drain, inspect the streams or close them. */
#ifndef CG_ASYNC_LOG_H
#define CG_ASYNC_LOG_H
#include <pthread.h>
#include "cg_log.h"

typedef struct {
    cg_log_t page;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int busy, stopping;
    uint64_t writes, write_ns, max_write_ns, deferred, waits, clock_errors;
    uint64_t peak_events, peak_batches, peak_windows;
} cg_async_log_t;

int cg_async_start(cg_async_log_t *a, const cg_log_t *src);
int cg_async_submit(cg_async_log_t *a, cg_log_t *src, int barrier);
int cg_async_stop(cg_async_log_t *a, cg_log_t *src);
#endif
