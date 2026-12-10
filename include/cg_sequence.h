/* Sequence integrity: modular comparison for 8/16/32/64-bit counters,
 * reorder window (bitmap, up to 64 positions) and generation (epoch) tracking.
 *
 * Generation contract (Swiss-clock review P0-01): the frame field source_boot_id is a MONOTONIC
 * generation number within a monitored session, not an opaque boot UUID.
 *   - the first frame of a session sets the current generation (any value);
 *   - the same generation: ordinary sequence checks;
 *   - a greater generation: a confirmed restart (new epoch, sequence state reset);
 *   - a smaller generation: STALE_EPOCH - refused, no state changes, however many restarts ago it was.
 * The counter never wraps: after UINT64_MAX every other value is smaller, i.e. stale. A source with
 * an opaque boot ID needs an adapter that maps it to this counter (not part of the MVP). */
#ifndef CG_SEQUENCE_H
#define CG_SEQUENCE_H

#include <stdint.h>

typedef enum {
    CG_SEQ_FIRST,
    CG_SEQ_IN_ORDER,
    CG_SEQ_GAP_PENDING,
    CG_SEQ_DUPLICATE,
    CG_SEQ_OUT_OF_ORDER,
    CG_SEQ_AMBIGUOUS,
    CG_SEQ_INVALID_ARGUMENT
} cg_seq_result_t;

/* Pure classification of `current` relative to the high-water mark (spec section 9.1),
 * generalised to bits = 8, 16, 32 or 64. */
cg_seq_result_t cg_seq_classify(unsigned bits, uint64_t previous_high_water,
                                uint64_t current, uint64_t *missing_count);

/* Exact signatures from the specification. */
cg_seq_result_t cg_check_sequence16(uint16_t previous_high_water, uint16_t current,
                                    uint16_t *missing_count);
cg_seq_result_t cg_check_sequence8(uint8_t previous_high_water, uint8_t current,
                                   uint8_t *missing_count);

typedef enum {
    CG_SEQT_FIRST,
    CG_SEQT_IN_ORDER,
    CG_SEQT_GAP,          /* missing = provisional count */
    CG_SEQT_DUPLICATE,
    CG_SEQT_REORDERED,    /* filled a pending gap */
    CG_SEQT_STALE,        /* behind high-water, outside reorder window */
    CG_SEQT_AMBIGUOUS,
    CG_SEQT_RESTART,      /* greater generation: treated as a new first packet */
    CG_SEQT_STALE_EPOCH,  /* smaller generation: refused, no rollback, no state change */
    CG_SEQT_OUT_OF_RANGE  /* value does not fit the configured width */
} cg_seq_outcome_t;

typedef struct {
    cg_seq_outcome_t outcome;
    uint64_t missing;    /* new provisional gap size (CG_SEQT_GAP) */
    uint64_t confirmed;  /* numbers that left the reorder window (or old session) now */
} cg_seq_update_t;

typedef struct {
    unsigned bits;
    unsigned window;      /* reorder window in packets, 1..64 */
    uint64_t mask;
    uint64_t half;
    int      has_first;
    uint64_t boot_id;     /* current generation */
    uint64_t high_water;
    uint64_t received;    /* bit i: sequence (high_water - i) received */
    uint64_t tracked;     /* bit i: position i belongs to the current session */
    uint64_t pending_missing;
    uint64_t confirmed_total;
} cg_seq_tracker_t;

/* Returns 0 on success, -1 on invalid width/window. */
int cg_seq_tracker_init(cg_seq_tracker_t *t, unsigned bits, unsigned window);
cg_seq_update_t cg_seq_tracker_update(cg_seq_tracker_t *t, uint64_t boot_id, uint64_t sequence);
/* Confirms every pending gap (FLUSH / end of session). Returns the confirmed count. */
uint64_t cg_seq_tracker_confirm_all(cg_seq_tracker_t *t);

#endif /* CG_SEQUENCE_H */
