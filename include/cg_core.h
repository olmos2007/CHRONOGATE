/* Portable temporal core: no QNX API, no dynamic allocation, no I/O.
 * Owns per-source sequence state, clock mapping, alignment groups and statistics. */
#ifndef CG_CORE_H
#define CG_CORE_H

#include <stdint.h>

#include "cg_alignment.h"
#include "cg_config.h"
#include "cg_emit.h"
#include "cg_protocol.h"
#include "cg_sequence.h"
#include "cg_types.h"

typedef enum {
    CG_CLOCKSTATE_NONE = 0,
    CG_CLOCKSTATE_OK,
    CG_CLOCKSTATE_UNKNOWN,
    CG_CLOCKSTATE_UNCERTAIN
} cg_clock_state_t;

/* Source lifecycle (audit P1-01): NEVER_SEEN until the first frame of the session; ACTIVE;
 * SILENT after silence_timeout without a frame; DRAINED after FLUSH (end of run: no silence or
 * never-seen reports until the source sends again). */
typedef enum {
    CG_SRC_NEVER_SEEN = 0,
    CG_SRC_ACTIVE,
    CG_SRC_SILENT,
    CG_SRC_DRAINED
} cg_source_life_t;

typedef struct {
    const cg_source_config_t *cfg; /* points into cg_core_t.cfg */
    cg_seq_tracker_t seq;
    int      has_arrival;
    uint64_t last_arrival_ns;
    cg_source_life_t life;
    int      never_seen_reported;
    int      group_index;  /* -1: not aligned */
    int      member_index; /* -1 with group_index >= 0: reference source */
    cg_clock_state_t clock_state;
    uint64_t frames;
    uint64_t gap_confirm_accum; /* confirmations are reported once per run, not once per frame */
    int64_t  age_floor_ns;      /* age consistency: smallest age of the learning frames */
    uint32_t age_learned;       /* learning frames seen so far in this session */
} cg_source_state_t;

typedef struct cg_core_stats_s {
    uint64_t batches;
    uint64_t busy_batches;
    uint64_t frames_received;
    uint64_t frames_accepted;
    uint64_t frames_rejected;
    uint64_t events_total;
    uint64_t anomalies_total;
    /* windows (Swiss-clock P0-04): by_status and by_reason each sum to windows_closed */
    uint64_t windows_closed;
    uint64_t windows_by_status[CG_WSTATUS_COUNT];
    uint64_t windows_by_reason[CG_CLOSE_COUNT];
    uint64_t window_records;      /* records handed to the window sink (== windows_closed) */
    uint64_t samples_evicted;     /* P0-03 reclaim under backpressure */
    /* V3.3: evidence and verdict counters each sum to windows_closed; losses are exact per reason */
    uint64_t windows_by_evidence[CG_EVIDENCE_COUNT];
    uint64_t windows_by_verdict[CG_VERDICT_COUNT];
    uint64_t samples_lost[CG_LOSS_REASONS];
    uint64_t ledger_merges;
    uint64_t ref_contract_violations;
} cg_core_stats_t;

typedef struct {
    uint32_t status;        /* CG_STATUS_OK or CG_STATUS_BUSY */
    uint32_t accepted;
    uint32_t rejected;
    uint32_t queue_depth;   /* buffered member samples */
    uint32_t queue_capacity;
    uint32_t pending_windows;
    uint32_t pending_capacity;
} cg_ingest_result_t;

/* FLUSH result: windows_closed / windows_timed_out are totals for the current session (all close
 * reasons / reason TIMEOUT), events_emitted counts the events produced by this flush. */
typedef struct {
    uint32_t windows_closed;
    uint32_t windows_timed_out;
    uint32_t events_emitted;
} cg_flush_result_t;

typedef struct {
    cg_config_t cfg;
    uint64_t session_start_ns;
    uint32_t source_count;
    cg_source_state_t sources[CG_MAX_SOURCES];
    uint32_t group_count;
    cg_align_group_t groups[CG_MAX_GROUPS];
    cg_emitter_t emitter;
    cg_core_stats_t stats;
    uint64_t session_base_closed;     /* group totals when the session began */
    uint64_t session_base_timed_out;
} cg_core_t;

/* Returns 0 on success. The config is copied. */
int  cg_core_init(cg_core_t *c, const cg_config_t *cfg, cg_event_sink_fn sink, void *sink_ctx);
/* Optional: receives one cg_window_record_t per terminally closed window (windows.csv). */
void cg_core_set_window_sink(cg_core_t *c, cg_window_sink_fn sink, void *ctx);
/* Resets runtime state (sequence, clocks, windows, lifecycle) for a new client session; now_ns is
 * the session start used by first_arrival_timeout. Stats are kept. */
void cg_core_begin_session(cg_core_t *c, uint64_t session_id, uint64_t now_ns);
void cg_core_ingest(cg_core_t *c, const cg_frame_wire_t *frames, uint32_t count,
                    uint64_t arrival_ns, uint64_t batch_id, cg_ingest_result_t *res);
/* Receive-time housekeeping: silence detection and window timeouts. */
void cg_core_tick(cg_core_t *c, uint64_t now_ns);
/* Closes every pending window (reason FLUSH), confirms every pending gap, marks sources DRAINED. */
void cg_core_flush(cg_core_t *c, uint64_t now_ns, cg_flush_result_t *res);
/* Session ended; if `unclean`, emits CLIENT_DISCONNECTED and closes open windows with reason
 * DISCONNECT, else with reason FLUSH. */
void cg_core_end_session(cg_core_t *c, uint64_t now_ns, int unclean);
uint32_t cg_core_queue_depth(const cg_core_t *c);
uint32_t cg_core_queue_capacity(const cg_core_t *c);
uint32_t cg_core_pending_windows(const cg_core_t *c);
uint32_t cg_core_pending_capacity(const cg_core_t *c);

#endif /* CG_CORE_H */
