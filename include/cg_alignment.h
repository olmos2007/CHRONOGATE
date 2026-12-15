/* Alignment Engine: one reference source opens a window per sample; each member source
 * contributes its nearest sample within tolerance. Matching uses normalised EVENT time only;
 * arrival time drives timeouts. Memory is bounded: fixed sample buffers and pending windows.
 *
 * Uncertainty (audit P1-03, exact bounds V3.3/S32-04): every sample carries its timestamp uncertainty u,
 * so its true time lies in [l, h] = [t-u, t+u]. For the n >= 2 selected samples the skew bounds are
 * exact for this interval model: lower = max(0, max(l_i) - min(h_i)), upper = max over i != j of
 * (h_i - l_j). A sample is never compared with itself (the V3.2 bound max(h) - min(l) did, and
 * overstated the upper bound up to twice).
 * lower > max_skew -> SKEW_EXCEEDED (proven); upper > max_skew >= lower -> SKEW_UNCERTAIN;
 * upper <= max_skew -> ALIGN_OK. Matching itself uses the nominal times: distance, then earlier time, then lower declared uncertainty.
 *
 * Outcome (Swiss-clock P0-04): every window ends exactly once. It gets a status (OK, SKEW_EXCEEDED,
 * SKEW_UNCERTAIN, INCOMPLETE, ABORTED) and, independently, a close reason (READY, TIMEOUT, FLUSH,
 * OVERFLOW, RESTART, DISCONNECT). One outcome event (ALIGN_OK / SKEW_EXCEEDED / SKEW_UNCERTAIN /
 * ALIGN_INCOMPLETE / WINDOW_ABORTED) and one window record are emitted per window, both carrying
 * window_id and close_reason. Counters by status and by reason each sum to windows_closed.
 *
 * Epochs (audit P1-04): when a group source starts a new generation, every open window of the group
 * ends ABORTED/RESTART and the restarted member's buffered samples are purged.
 *
 * Progress under backpressure (Swiss-clock P0-03): a member sample is "reclaimable" when no open
 * window needs it (no pending reference within its tolerance) and it has waited at least the group
 * timeout since arrival - the same receive-time budget a window gets to wait for its members. With
 * overflow_policy = backpressure a full buffer may give up reclaimable samples (SAMPLE_EVICTED).
 *
 * Lifecycle (V3.3, N32-01; docs/protocol.md "Sample lifecycle"): one usefulness rule decides, for
 * admission, commit, late arrival, retention and overflow, whether a member sample is kept, dropped
 * silently (no window can ever use it) or dropped with a loss-ledger entry. A late but useful sample
 * is kept independently of batch boundaries. Windows get evidence (COMPLETE / PARTIAL / UNKNOWN) from
 * the significant ledger entries, the reference lateness contract and early closes, and a verdict
 * (PASS / FAIL / INDETERMINATE) from status and evidence. Deadline is exclusive: arrival >= deadline
 * is late. */
#ifndef CG_ALIGNMENT_H
#define CG_ALIGNMENT_H

#include <stdint.h>

#include "cg_config.h"
#include "cg_emit.h"
#include "cg_types.h"

typedef struct {
    uint64_t t_ns;        /* normalised capture time */
    uint64_t sequence;
    uint64_t boot_id;
    uint64_t arrival_ns;
    uint32_t unc_ns;      /* timestamp + mapping uncertainty */
    /* Age check (docs/age_check.md), all 0 when it is off or still learning: the band, the uncertainty
     * before the age widened it, and the signed age deviation a = age - floor. Member selection uses them. */
    uint32_t age_band_ns;
    int64_t age_dev_ns;
    uint32_t decl_unc_ns;
} cg_sample_t;

typedef struct {
    uint64_t window_id;   /* per group, from 1, never reused within a session */
    uint64_t t_ref_ns;
    uint64_t created_arrival_ns;
    uint64_t ref_sequence;
    uint64_t ref_boot_id;
    uint32_t ref_unc_ns;
    uint32_t ref_late;    /* the reference arrived below W_ref (broke its lateness contract) */
    uint32_t ref_age_band_ns;   /* the reference's age check, as in cg_sample_t */
    int64_t ref_age_dev_ns;
    uint32_t ref_decl_unc_ns;
} cg_window_t;

/* Loss ledger (V3.3, N32-01): every potentially useful member sample that leaves the buffer is
 * recorded as an interval of capture times with a reason. Exact counters per reason never merge.
 * When the ledger is full, the two same-reason entries with the smallest combined span merge: the
 * interval only widens, so a merged entry can make a window PARTIAL unnecessarily but never COMPLETE
 * falsely. Entries no open or future window can reach are pruned. */
typedef enum {
    CG_LOSS_RETENTION = 0,   /* older than latest - retention while still useful */
    CG_LOSS_EVICTED,         /* adaptive backpressure reclaimed it (SAMPLE_EVICTED) */
    CG_LOSS_OVERFLOW,        /* drop_oldest (QUEUE_OVERFLOW) */
    CG_LOSS_CONTRACT,        /* only a reference breaking its lateness contract could have used it */
    CG_LOSS_REASON_COUNT
} cg_loss_reason_t;
_Static_assert(CG_LOSS_REASON_COUNT == CG_LOSS_REASONS, "loss reason names");

typedef struct {
    uint64_t t_lo;
    uint64_t t_hi;
    uint64_t count;
    uint32_t reason;         /* cg_loss_reason_t */
    uint32_t merged;         /* 1 = widened by a merge (or holds several samples) */
} cg_loss_entry_t;

#define CG_LOSS_LEDGER 32u

/* Usefulness of a member sample with capture time t for references that may still open windows. */
typedef enum {
    CG_USE_USEFUL = 0,       /* some admissible future reference could select it */
    CG_USE_CONTRACT_EXCLUDED,/* t + tolerance < W_ref: only a reference breaking its contract could */
    CG_USE_EXCLUDED          /* t + tolerance <= last closed reference: no reference ever can */
} cg_usefulness_t;

typedef struct {
    uint32_t source_id;
    uint64_t tolerance_ns;
    uint64_t max_lateness_ns;
    uint64_t retention_ns;
    uint32_t count;
    cg_sample_t samples[CG_SOURCE_BUFFER_CAPACITY]; /* sorted by t_ns ascending */
    int      has_latest;
    uint64_t latest_ns;
    int      has_closed_horizon;
    uint64_t closed_horizon_ns; /* max(t_ref + tolerance) over closed windows */
    uint32_t ledger_count;
    cg_loss_entry_t ledger[CG_LOSS_LEDGER];
} cg_align_member_t;

typedef struct {
    uint32_t group_id;
    uint32_t reference_source;
    uint64_t max_skew_ns;
    uint64_t timeout_ns;
    int      reclaim_on_full;   /* backpressure policy: evict reclaimable samples; else drop oldest */
    uint64_t next_window_id;
    uint32_t member_count;
    cg_align_member_t members[CG_MAX_GROUP_MEMBERS];
    uint32_t pending_count;
    cg_window_t pending[CG_MAX_PENDING_WINDOWS]; /* sorted by t_ref_ns ascending */
    int      has_closed;
    uint64_t last_closed_ref_ns;
    /* reference lateness contract: W_ref = latest reference - its max_lateness. A reference at or above
     * W_ref is on time; member samples with t + tolerance < W_ref are excluded by contract. */
    uint64_t ref_max_lateness_ns;
    int      ref_has_latest;
    uint64_t ref_latest_ns;
    /* statistics (kept across sessions) */
    uint64_t windows_closed;                       /* every terminal window, ABORTED included */
    uint64_t windows_timed_out;                    /* == by_reason[CG_CLOSE_TIMEOUT] */
    uint64_t by_status[CG_WSTATUS_COUNT];
    uint64_t by_reason[CG_CLOSE_COUNT];
    uint64_t overflow_count;
    uint64_t samples_evicted;
    uint64_t samples_lost[CG_LOSS_REASON_COUNT]; /* exact, per reason */
    uint64_t ledger_merges;
    uint64_t ref_contract_violations;
    uint64_t by_evidence[CG_EVIDENCE_COUNT];
    uint64_t by_verdict[CG_VERDICT_COUNT];
} cg_align_group_t;

typedef struct {
    uint32_t closed;
    uint32_t timed_out; /* closed with reason TIMEOUT */
} cg_align_poll_result_t;

typedef enum {
    CG_ALIGN_POLL = 0,          /* close READY / TIMEOUT windows only */
    CG_ALIGN_FORCE_FLUSH,       /* close everything, reason FLUSH */
    CG_ALIGN_FORCE_DISCONNECT   /* close everything, reason DISCONNECT */
} cg_align_force_t;

void cg_align_init(cg_align_group_t *g, const cg_group_config_t *gc, const cg_config_t *cfg);
void cg_align_reset_runtime(cg_align_group_t *g);
int  cg_align_member_index(const cg_align_group_t *g, uint32_t source_id); /* -1 if not a member */
uint32_t cg_align_free_slots(const cg_align_group_t *g, int member_index);
/* Samples of the member that may be evicted at `now` (see "Progress" above). extra_refs: reference
 * times that will open windows before the samples are needed (the batch under admission). */
uint32_t cg_align_reclaimable(const cg_align_group_t *g, int member_index, uint64_t now,
                              const uint64_t *extra_refs, uint32_t n_extra);
/* Admission plan (V3.3: the same predicate as commit, retention, late arrival and overflow).
 * would_store: 0 only if commit will certainly not store a member sample with time t (EXCLUDED, or
 * past retention and not needed). room: free slots plus samples the active policy may give up for it
 * (excluded, contract-excluded and retention-late ones always, reclaimable ones under adaptive
 * backpressure). usefulness: the class of t now (open windows only, no batch references).
 * opens_window: would a reference at t open a window (not late, not already open)? */
int      cg_align_would_store(const cg_align_group_t *g, int member_index, uint64_t t,
                              const uint64_t *refs, uint32_t n_refs);
uint32_t cg_align_room(const cg_align_group_t *g, int member_index, uint64_t now,
                       const uint64_t *refs, uint32_t n_refs);
int      cg_align_opens_window(const cg_align_group_t *g, uint64_t t);
cg_usefulness_t cg_align_usefulness(const cg_align_group_t *g, int member_index, uint64_t t);
uint32_t cg_align_pending_free(const cg_align_group_t *g);
uint32_t cg_align_depth(const cg_align_group_t *g);
uint32_t cg_align_capacity(const cg_align_group_t *g);

void cg_align_add_reference(cg_align_group_t *g, const cg_sample_t *s, cg_emitter_t *em);
/* now = arrival of the batch (receive time) for the reclaim rule. */
void cg_align_add_member(cg_align_group_t *g, int member_index, const cg_sample_t *s, uint64_t now,
                         cg_emitter_t *em);
/* Commit with the same future-reference reservations used by admission. */
void cg_align_add_member_reserved(cg_align_group_t *g, int member_index, const cg_sample_t *s, uint64_t now,
                         cg_emitter_t *em, const uint64_t *refs, uint32_t n_refs);
/* Close expired windows before admitting new frames; no retention pass. */
void cg_align_expire(cg_align_group_t *g, uint64_t now, cg_emitter_t *em);
cg_align_poll_result_t cg_align_poll(cg_align_group_t *g, uint64_t now_arrival_ns, cg_align_force_t force,
                                     cg_emitter_t *em);
/* A group source started a new generation: every open window ends ABORTED/RESTART; member_index >= 0
 * also purges that member's samples and horizons, member_index < 0 (the reference) resets the
 * closed-window horizon. */
/* Exact upper skew bound from the two largest upper ends and two smallest lower ends with sample
 * identities (id < 0 = empty). Returns 0 for fewer than two samples. Exposed for tests and oracles. */
uint64_t cg_align_exact_upper(uint64_t hi1, int hi1_id, uint64_t hi2, int hi2_id,
                              uint64_t lo1, int lo1_id, uint64_t lo2, int lo2_id);

void cg_align_source_restart(cg_align_group_t *g, int member_index, uint64_t now, cg_emitter_t *em);

#endif /* CG_ALIGNMENT_H */
