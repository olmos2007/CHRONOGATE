/* Deterministic scenario: the list of frames cg_replay sends and when.
 * Times are offsets from the start of the run; cg_replay rebases them on CLOCK_MONOTONIC at start.
 * The same list can be generated from the config (SIMULATE) or read from CSV (REPLAY). */
#ifndef CG_SCENARIO_H
#define CG_SCENARIO_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cg_config.h"
#include "cg_protocol.h"

#define CG_SCENARIO_NO_FAULT (-1)

typedef struct {
    uint64_t send_offset_ns;     /* when the client should send it */
    int64_t  capture_offset_ns;  /* event time in the common scale, relative to run start */
    uint64_t boot_id;
    uint64_t sequence;
    uint32_t source_id;
    uint32_t uncertainty_ns;
    int32_t  fault;              /* cg_fault_kind_t that shaped this frame, or CG_SCENARIO_NO_FAULT */
    uint32_t fault_id;
    uint64_t order;              /* stable tie-break for sorting */
} cg_scenario_frame_t;

/* Upper bound on the number of frames generate() can produce for cfg. */
size_t cg_scenario_capacity_needed(const cg_config_t *cfg);
/* Returns 0 on success, -1 if cap is too small or the config has no sources. Output is sorted by send time. */
int cg_scenario_generate(const cg_config_t *cfg, cg_scenario_frame_t *out, size_t cap, size_t *count);
void cg_scenario_sort(cg_scenario_frame_t *frames, size_t count);

/* CSV I/O: send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id */
int cg_scenario_write_csv(FILE *fp, const cg_scenario_frame_t *frames, size_t count);
/* Returns 0 on success; on error writes "line N: ..." into err. Sorts by send time. */
int cg_scenario_read_csv(FILE *fp, cg_scenario_frame_t *frames, size_t cap, size_t *count, char *err, size_t errlen);

/* Checks every frame BEFORE a run starts (audit P0-01): source exists, send offset in
 * [0, horizon], capture offset in [-horizon, +horizon], sequence fits the source width, fault label
 * consistent with the config. A representable but anomalous timestamp (e.g. capture far in the
 * past inside the horizon) is accepted: detecting it is the monitor's job. Returns 0 or -1 + err. */
typedef struct {
    uint64_t max_send_offset_ns;
    int64_t  min_capture_offset_ns;
    int64_t  max_capture_offset_ns;
} cg_scenario_bounds_t;

int cg_scenario_validate(const cg_config_t *cfg, const cg_scenario_frame_t *frames, size_t count,
                         cg_scenario_bounds_t *bounds, char *err, size_t errlen);

/* Batching shared by cg_replay and cg_host_sim (audit P0-02).
 * Next send instant = next frame's send offset, rounded up to a multiple of batch_period_ns (if > 0),
 * with checked arithmetic. A READY result always carries at least one frame and advances the cursor. */
typedef struct {
    const cg_scenario_frame_t *frames;
    size_t   count;
    size_t   next;
    uint64_t batch_period_ns;
    uint32_t max_batch;
} cg_batcher_t;

typedef enum {
    CG_BATCH_RANGE_ERROR = -1, /* rounding not representable, or internal invariant broken */
    CG_BATCH_EOF = 0,
    CG_BATCH_READY = 1
} cg_batch_status_t;

/* Returns 0, or -1 if max_batch is not 1..CG_MAX_BATCH or the period exceeds the horizon limit. */
int cg_batcher_init(cg_batcher_t *b, const cg_scenario_frame_t *frames, size_t count,
                    uint64_t batch_period_ns, uint32_t max_batch);
cg_batch_status_t cg_batcher_next(cg_batcher_t *b, uint64_t *send_offset_ns,
                                  const cg_scenario_frame_t **out, size_t cap, size_t *n);
/* Catch-up batching for a sender that runs on a real clock (cg_replay). now_offset_ns is that clock on the
 * scenario's time scale. On time (now_offset_ns <= the next send instant) it is exactly cg_batcher_next.
 * Behind the schedule, the batch also takes every later frame that is already due (send offset <=
 * now_offset_ns), in order and up to max_batch, and its send instant becomes the last frame's send offset
 * (rounded up to the period), so no frame is ever sent before its own send instant. Only the grouping of
 * frames into messages changes, never their order or content. At most max_extra frames are added (the
 * sender's backpressure window; 0 = plain schedule); *extra counts the frames added. */
cg_batch_status_t cg_batcher_next_due(cg_batcher_t *b, uint64_t now_offset_ns, size_t max_extra, uint64_t *send_offset_ns,
                                      const cg_scenario_frame_t **out, size_t cap, size_t *n, size_t *extra);

/* Backpressure window for catch-up batching (AIMD, as in TCP congestion control): how many frames a late
 * sender may add to a batch. Starts at 1 and doubles on every accepted batch up to a threshold, then grows
 * by one; a BUSY reply (the batch did not fit the monitor's buffers) closes it to 0 and halves the
 * threshold. Under sustained backpressure the sender is back to the plain schedule after one BUSY. */
typedef struct {
    uint32_t window;    /* frames a batch may take beyond the plain schedule */
    uint32_t threshold; /* end of the doubling phase */
    uint32_t max;       /* upper bound (the batch limit) */
    uint64_t busy;      /* BUSY replies seen */
} cg_catch_up_window_t;
void cg_catch_up_init(cg_catch_up_window_t *w, uint32_t max);
void cg_catch_up_on_reply(cg_catch_up_window_t *w, int busy);

/* Builds a wire frame. capture_common_ns is the event time already rebased on the monitor's
 * CLOCK_MONOTONIC; the raw value is derived from the source's clock domain. Returns 0 on success. */
int cg_build_wire_frame(const cg_config_t *cfg, const cg_scenario_frame_t *sf, uint64_t capture_common_ns,
                        cg_frame_wire_t *out);

#endif /* CG_SCENARIO_H */
