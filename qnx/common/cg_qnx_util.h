/* Small QNX-side helpers shared by cg_monitor and cg_replay. */
#ifndef CG_QNX_UTIL_H
#define CG_QNX_UTIL_H

#include <errno.h>
#include <stdint.h>
#include <time.h>

/* Returns 0 and the CLOCK_MONOTONIC time in ns, or -1 if the clock cannot be read. */
static inline int cg_qnx_now(uint64_t *out)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0) return -1;
    *out = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    return 0;
}

static inline struct timespec cg_qnx_timespec(uint64_t ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / UINT64_C(1000000000));
    ts.tv_nsec = (long)(ns % UINT64_C(1000000000));
    return ts;
}

/* Sleeps until an absolute CLOCK_MONOTONIC time. Returns 0, or the error (EINTR on a signal). */
static inline int cg_qnx_sleep_until(uint64_t deadline_ns)
{
    const struct timespec ts = cg_qnx_timespec(deadline_ns);
    return clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

static inline int cg_qnx_sleep_ns(uint64_t ns)
{
    const struct timespec ts = cg_qnx_timespec(ns);
    return nanosleep(&ts, NULL);
}

#endif /* CG_QNX_UTIL_H */
