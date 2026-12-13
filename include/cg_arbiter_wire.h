/* cg_arbiter_wire.h - one control frame between a controller and the arbiter, as text and as a fixed
 * binary record. Portable: the host process (arbiter/cg_arbiter_host.c) and the QNX resource manager
 * (qnx/cg_arbiter/) share this conversion, so the frames the host tests check are converted exactly as
 * the target would convert them. The QNX devctl codes live in qnx/cg_arbiter/cg_arbiter_devctl.h. */
#ifndef CG_ARBITER_WIRE_H
#define CG_ARBITER_WIRE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cg_arbiter.h"

#define CG_ARB_WIRE_VERSION 1u
#define CG_ARB_WIRE_PROTOCOL_ERROR 1u /* flags: the request could not be parsed */
#define CG_ARB_WIRE_LINE_MAX 1024

typedef struct {
    int32_t verdict;        /* cg_arb_verdict_t */
    int32_t has_window;     /* 0: no window reference instant given */
    int64_t verdict_t_ns;
    double alpha_deg, bank_deg, ias_mps; /* as measured; NaN = missing */
} cg_arb_wire_lane_t;

typedef struct {
    uint32_t version;       /* CG_ARB_WIRE_VERSION */
    uint32_t flags;         /* CG_ARB_WIRE_PROTOCOL_ERROR */
    uint32_t cmd_seq;
    uint32_t reserved;
    int64_t t_ns, cmd_t_ns;
    double nz_g, p_dps, throttle; /* as produced by the controller; NaN = missing */
    cg_arb_wire_lane_t lane[CG_ARB_LANES];
} cg_arb_wire_req_t;

typedef struct {
    uint32_t version;
    uint32_t reasons;
    int32_t decision, mode, lane;
    int32_t nz_mg, p_mdps, thr_pm;
    uint64_t frame;
} cg_arb_wire_rep_t;

/* what the arbiter has decided so far; the summary JSON and the QNX status record carry it */
#define CG_ARB_WIRE_REASON_BITS 17
typedef struct {
    uint64_t frames, protocol_errors, lane_switches;
    uint64_t decisions[3], modes[3];          /* indexed by cg_arb_decision_t / cg_arb_mode_t */
    uint64_t reason_bits[CG_ARB_WIRE_REASON_BITS]; /* frames with reason bit b set */
} cg_arb_wire_stats_t;

_Static_assert(sizeof(cg_arb_wire_lane_t) == 40, "lane record layout");
_Static_assert(sizeof(cg_arb_wire_req_t) == 136, "request record layout");
_Static_assert(sizeof(cg_arb_wire_rep_t) == 40, "reply record layout");

/* text request (see arbiter/cg_arbiter_host.c) -> record; 0 ok, -1 protocol error (req->flags set) */
int cg_arb_wire_parse_line(char *line, cg_arb_wire_req_t *req);
/* record -> integer input; values converted once by cg_arb_from_double. A protocol error or an unknown
   version gives an input without a trusted lane and with a non-advancing frame time. */
void cg_arb_wire_to_input(const cg_arb_wire_req_t *req, const cg_arb_state_t *s, cg_arb_input_t *in);
void cg_arb_wire_reply(const cg_arb_output_t *out, uint64_t frame, cg_arb_wire_rep_t *rep);
/* "frame,decision,mode,lane,nz_mg,p_mdps,thr_pm,reasons_hex,reasons" without newline; returns length */
int cg_arb_wire_format_reply(const cg_arb_wire_rep_t *rep, char *buf, size_t n);

/* Reads the next non-empty request line (at most CG_ARB_WIRE_LINE_MAX bytes; a longer line is consumed
   and becomes a protocol error). Returns 1 with *req filled, 0 at end of input. */
int cg_arb_wire_read_request(FILE *f, cg_arb_wire_req_t *req);

/* One arbitration frame exactly as every front end runs it (host process and QNX resource manager):
   record -> input -> cg_arb_step -> statistics -> reply record. */
void cg_arb_wire_serve(const cg_arb_config_t *c, cg_arb_state_t *s, cg_arb_wire_stats_t *st,
                       const cg_arb_wire_req_t *req, cg_arb_wire_rep_t *rep);

/* Writes the chronogate.arbiter_summary/1 JSON atomically (path.tmp, then rename). 0 ok, -1 error. */
int cg_arb_wire_write_summary(const char *path, const cg_arb_wire_stats_t *st, int complete);

#endif
