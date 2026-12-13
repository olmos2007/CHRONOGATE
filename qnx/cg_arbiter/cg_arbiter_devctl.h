/* cg_arbiter_devctl.h - devctl() interface of the arbiter resource manager (cg_arbiter_rm.c).
 * QNX only. The records are the portable ones of include/cg_arbiter_wire.h, so a frame sent here is
 * converted by exactly the code the host tests check. NOT yet built with a real SDP (TARGET-PENDING). */
#ifndef CG_ARBITER_DEVCTL_H
#define CG_ARBITER_DEVCTL_H

#include <devctl.h>
#include <stdint.h>

#include "cg_arbiter_wire.h"

#define CG_ARB_DEVICE "/dev/cg_arbiter"

/* STEP sends a request record and gets the reply record back in the same buffer */
typedef union {
    cg_arb_wire_req_t req;
    cg_arb_wire_rep_t rep;
} cg_arb_devctl_step_t;

typedef struct {
    uint32_t version;              /* CG_ARB_WIRE_VERSION */
    int32_t mode, lane;            /* of the last frame */
    uint32_t time_source;          /* 0: CLOCK_MONOTONIC of the arbiter, 1: the request's t_ns (tests) */
    uint64_t max_step_ns;          /* longest cg_arb_wire_serve() so far, CLOCK_MONOTONIC */
    cg_arb_wire_stats_t stats;
} cg_arb_devctl_status_t;

/* one control frame; needs the device open for writing (one writer at a time) */
#define CG_ARB_DCMD_STEP __DIOTF(_DCMD_MISC, 0xA1, cg_arb_devctl_step_t)
/* counters and the slowest frame; any open */
#define CG_ARB_DCMD_STATUS __DIOF(_DCMD_MISC, 0xA2, cg_arb_devctl_status_t)
/* back to the start state (FALLBACK, dwell) and zero counters; only if started with --allow-reset */
#define CG_ARB_DCMD_RESET __DION(_DCMD_MISC, 0xA3)

#endif /* CG_ARBITER_DEVCTL_H */
