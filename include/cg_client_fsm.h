/* One portable client automaton for the host simulator and cg_replay (V3.3 stage C, K-02).
 *
 * States: CONNECTING -> HELLO -> SCHEDULE -> SEND [-> BUSY_RETRY -> SEND]* -> SCHEDULE ... ->
 * FLUSH -> STATS -> DONE, or ABORT / UNKNOWN_OUTCOME. The platform supplies adapters (clock, sleep,
 * connect, call, batch source, attempt log, stop request); every decision - deadlines, retries,
 * what is skipped and what failed - is taken here, with cg_budget, so that host and target decide the
 * same way on the same history. The automaton never resends after an unknown outcome (a SEND or
 * REPLY timeout, or a transport failure): the request may have been executed.
 *
 * Counters (cg_client_summary_t): busy_replies (received), retry_attempts (sent), skipped_operations
 * (control requests not started because the data phase did not end cleanly or no budget was left),
 * failed_operations (control requests started that did not succeed). */
#ifndef CG_CLIENT_FSM_H
#define CG_CLIENT_FSM_H

#include <stddef.h>
#include <stdint.h>

#include "cg_budget.h"
#include "cg_protocol.h"
#include "cg_summary.h"

typedef enum {
    CG_CS_CONNECTING = 0,
    CG_CS_HELLO,
    CG_CS_SCHEDULE,
    CG_CS_SEND,
    CG_CS_BUSY_RETRY,
    CG_CS_FLUSH,
    CG_CS_STATS,
    CG_CS_DONE,
    CG_CS_ABORT,
    CG_CS_UNKNOWN_OUTCOME,
    CG_CS_COUNT
} cg_client_state_t;

/* Result of one transport operation. NOT_FOUND only from connect (the server is not up yet). */
typedef enum {
    CG_IO_OK = 0,
    CG_IO_SEND_TIMEOUT,     /* the request may not have been delivered: outcome unknown */
    CG_IO_REPLY_TIMEOUT,    /* delivered, no reply in time: outcome unknown */
    CG_IO_TRANSPORT,        /* transport failure: outcome unknown */
    CG_IO_NOT_FOUND
} cg_io_result_t;

typedef enum {
    CG_OUT_COMPLETE = 0,    /* every batch acknowledged, FLUSH and STATS succeeded */
    CG_OUT_INCOMPLETE,      /* data delivered with dropped batches or a failed control request */
    CG_OUT_STRICT_STOP,     /* a batch stayed BUSY past its budget and the policy stops the run */
    CG_OUT_DEADLINE,        /* the run deadline left no time for the next step */
    CG_OUT_CLOCK_ERROR,     /* clock read or sleep failed, or the clock went backwards */
    CG_OUT_UNKNOWN_OUTCOME, /* a batch's outcome is unknown (timeout / transport): not resent */
    CG_OUT_PROTOCOL_ERROR,  /* a malformed or refused reply */
    CG_OUT_INTERRUPTED,     /* stop requested */
    CG_OUT_CONNECT_FAILED,
    CG_OUT_HELLO_FAILED,
    CG_OUT_SOURCE_ERROR,    /* the batch source could not build the next batch */
    CG_OUT_COUNT
} cg_client_outcome_t;

typedef struct {
    uint64_t request_id;
    uint32_t attempt;
    uint32_t frames;
    uint64_t send_offset_ns;  /* scheduled send time relative to the schedule origin */
    uint64_t start_ns, end_ns;
    cg_io_result_t io;
    const cg_batch_ack_wire_t *ack;  /* NULL unless io == CG_IO_OK */
} cg_client_attempt_t;

typedef struct {
    void *ctx;
    /* 0 on success. The automaton also refuses a clock that goes backwards. */
    int (*now)(void *ctx, uint64_t *now_ns);
    /* Waits until target_ns (already checked against the budget); 0 on success. */
    int (*sleep_until)(void *ctx, uint64_t target_ns);
    cg_io_result_t (*connect)(void *ctx, uint64_t timeout_ns);
    cg_io_result_t (*call)(void *ctx, const void *req, size_t req_len, void *rep, size_t rep_cap,
                           uint64_t timeout_ns, size_t *rep_len);
    /* Fills msg->frames and *n, *send_offset_ns; returns 1 for a batch, 0 at the end, -1 on error. */
    int (*next_batch)(void *ctx, cg_frame_batch_wire_t *msg, uint32_t *n, uint64_t *send_offset_ns);
    void (*on_attempt)(void *ctx, const cg_client_attempt_t *a);   /* optional (ipc.csv) */
    int (*stop_requested)(void *ctx);                               /* optional (signals) */
} cg_client_io_t;

typedef struct {
    uint64_t run_deadline_ns;    /* absolute; UINT64_MAX = none */
    uint64_t schedule_origin_ns; /* send time = origin + send_offset */
    int      paced;              /* 0 = send as soon as possible (flood) */
    uint32_t connect_attempts;   /* >= 1 */
    uint64_t connect_pause_ns;
    uint64_t ipc_timeout_ns;     /* > 0: limit of every call */
    cg_limit_t busy_limit;       /* time for BUSY retries of one batch, from its first BUSY */
    uint32_t retries;            /* BUSY retries per batch */
    uint64_t retry_pause_ns;     /* 0 = immediate retry */
    uint64_t retry_pause_max_ns; /* > retry_pause_ns: the pause doubles after every BUSY reply of a batch
                                  * up to this cap (cg_busy_pause); otherwise the pause is fixed */
    int      stop_on_busy;       /* a batch given up after BUSY stops the run (strict policy, --on-busy abort) */
    uint64_t control_limit_ns;   /* time for FLUSH + STATS */
    const uint8_t *config_digest;
} cg_client_params_t;

#define CG_CLIENT_TRACE 64u
typedef struct {
    cg_client_state_t state;
    cg_client_outcome_t outcome;
    cg_client_summary_t *sum;    /* counters are written here */
    uint64_t last_now_ns;
    int has_now;
    uint32_t controls_left;      /* FLUSH and STATS not yet started or skipped */
    uint32_t trace_len;          /* state entries (the first CG_CLIENT_TRACE kept) */
    cg_client_state_t trace[CG_CLIENT_TRACE];
    char why[96];                /* reason of the last protocol error */
} cg_client_t;

/* Runs the whole session; returns the outcome (also in c->outcome). */
cg_client_outcome_t cg_client_run(cg_client_t *c, cg_client_summary_t *sum, const cg_client_params_t *p,
                                  const cg_client_io_t *io);

const char *cg_client_state_name(cg_client_state_t s);
const char *cg_client_outcome_name(cg_client_outcome_t o);

#endif /* CG_CLIENT_FSM_H */
