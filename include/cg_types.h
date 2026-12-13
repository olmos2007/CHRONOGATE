/* Common limits, event types and the event record shared by core, log and tools. */
#ifndef CG_TYPES_H
#define CG_TYPES_H

#include <stdint.h>

/* Compile-time bounds: all core memory is static and sized by these. */
#define CG_MAX_SOURCES            8u
#define CG_MAX_DOMAINS            8u
#define CG_MAX_GROUPS             2u
#define CG_MAX_GROUP_MEMBERS      7u
#define CG_SOURCE_BUFFER_CAPACITY 256u
#define CG_MAX_PENDING_WINDOWS    32u
#define CG_MAX_FAULTS             32u
#define CG_NAME_MAX               32u
#define CG_SEQ_MAX_REORDER_WINDOW 64u

#define CG_AGE_UNKNOWN INT64_MIN

typedef enum {
    CG_EV_ACCEPT = 0,             /* frame processed; carries age / mapping status */
    CG_EV_DUPLICATE,              /* same sequence seen again */
    CG_EV_GAP_PENDING,            /* forward jump; value = provisional missing count */
    CG_EV_GAP_CONFIRMED,          /* missing numbers left the reorder window; value = count */
    CG_EV_REORDERED,              /* late packet filled a pending gap (inside reorder window) */
    CG_EV_STALE_SEQUENCE,         /* behind high-water mark, outside reorder window */
    CG_EV_SEQ_AMBIGUOUS,          /* delta == half range */
    CG_EV_SOURCE_RESTART,         /* greater generation (source_boot_id); sequence state reset */
    CG_EV_CLOCK_DOMAIN_UNKNOWN,   /* no mapping: age/skew not computed (emitted on transition) */
    CG_EV_CLOCK_MAPPING_UNCERTAIN,/* mapping uncertainty above limit (emitted on transition) */
    CG_EV_FUTURE_TIMESTAMP,       /* mapped capture time is after arrival beyond uncertainty */
    CG_EV_AGE_EXCEEDED,           /* age > max_age; value = age */
    CG_EV_LATE_SAMPLE,            /* arrived after a window that needed it was closed */
    CG_EV_QUEUE_OVERFLOW,         /* buffer or pending-window overflow (drop_oldest policy) */
    CG_EV_ALIGN_OK,               /* window closed, all members matched; value = skew */
    CG_EV_SKEW_EXCEEDED,          /* window closed, all matched, skew > max; value = skew */
    CG_EV_ALIGN_INCOMPLETE,       /* window closed with missing members; value = missing count */
    CG_EV_MISSING_SAMPLE,         /* member had no sample at all */
    CG_EV_NO_MATCH_IN_WINDOW,     /* member had samples, none within tolerance; value = distance */
    CG_EV_WINDOW_TIMEOUT,         /* member watermark never passed the window before timeout */
    CG_EV_SOURCE_SILENT,          /* no arrival for silence_timeout (receive time) */
    CG_EV_UNKNOWN_SOURCE,         /* source_id not configured; frame rejected */
    CG_EV_INVALID_FRAME,          /* sequence outside configured width; frame rejected */
    CG_EV_CLIENT_DISCONNECTED,    /* session ended without FLUSH; windows force-closed */
    CG_EV_BACKPRESSURE,           /* batch refused with BUSY; value = frames refused */
    CG_EV_SOURCE_NEVER_SEEN,      /* no first frame within first_arrival_timeout of session start */
    CG_EV_SOURCE_RECOVERED,       /* first frame after SOURCE_SILENT / SOURCE_NEVER_SEEN; value = gap */
    CG_EV_CLOCK_DOMAIN_MISMATCH,  /* frame's clock_domain_id != the source's; frame rejected; value = expected */
    CG_EV_AGE_UNCERTAIN,          /* age +/- uncertainty straddles max_age; value = nominal age */
    CG_EV_SKEW_UNCERTAIN,         /* skew bounds straddle max_skew; value = nominal skew */
    CG_EV_STALE_EPOCH,            /* packet of an older generation; frame rejected, no state change */
    CG_EV_WINDOW_ABORTED,         /* open window discarded: a group source restarted (new epoch) */
    CG_EV_MEMBER_NOT_READY,       /* member not ready when a window was closed early (FLUSH, OVERFLOW,
                                     DISCONNECT - see close_reason); TIMEOUT uses WINDOW_TIMEOUT */
    CG_EV_SAMPLE_EVICTED,         /* member sample dropped under backpressure to keep the stream moving:
                                     no open window needed it and it waited the group timeout */
    CG_EV_WINDOW_MEMBER,          /* V3.3: one per selected sample of a closing window, the reference
                                     first, then members in group order, before the outcome event:
                                     capture_ns / uncertainty_ns of the sample, sequence, boot_id,
                                     value = |capture - reference| (0 for the reference) */
    CG_EV_COUNT
} cg_event_type_t;

/* Window outcome (Swiss-clock P0-04): every window ends exactly once with a status (quality of the
 * result) and, separately, a close reason (why it ended). The two are independent: a window can be
 * OK and closed by TIMEOUT. */
typedef enum {
    CG_WSTATUS_OK = 0,
    CG_WSTATUS_SKEW_EXCEEDED,
    CG_WSTATUS_SKEW_UNCERTAIN,
    CG_WSTATUS_INCOMPLETE,       /* at least one member without a matching sample */
    CG_WSTATUS_ABORTED,          /* discarded because a group source started a new generation */
    CG_WSTATUS_COUNT
} cg_window_status_t;

/* V3.3 evidence-aware outcome. The window status above is the MEASUREMENT of the selected samples.
 * Evidence says whether data that could have changed that selection was lost; the contract verdict
 * follows from both (docs/protocol.md "Window verdict"). */
typedef enum {
    CG_EVIDENCE_COMPLETE = 0,    /* no recorded loss could have changed the selection */
    CG_EVIDENCE_PARTIAL,         /* a recorded loss, a reference contract breach or an early close may have */
    CG_EVIDENCE_UNKNOWN,         /* not evaluated (aborted window) or not recorded (legacy artefacts) */
    CG_EVIDENCE_COUNT
} cg_evidence_t;

typedef enum {
    CG_VERDICT_PASS = 0,         /* every admissible interpretation satisfies max_skew */
    CG_VERDICT_FAIL,             /* every admissible interpretation violates it, evidence complete */
    CG_VERDICT_INDETERMINATE,    /* anything else */
    CG_VERDICT_COUNT
} cg_verdict_t;

/* Why evidence is not complete (bit set, windows.csv evidence_flags). */
#define CG_EVF_LOSS        1u    /* a retention/eviction/overflow loss lies within the selection distance */
#define CG_EVF_CONTRACT    2u    /* the reference broke its lateness contract and a contract-excluded sample was near */
#define CG_EVF_MERGED      4u    /* decided on a merged (widened) loss interval: conservative */
#define CG_EVF_EARLY_CLOSE 8u    /* closed by OVERFLOW/DISCONNECT before a member's watermark passed */
#define CG_EVF_ALL         15u

/* Loss ledger reasons (cg_alignment.h cg_loss_reason_t), named for artefacts. */
#define CG_LOSS_REASONS    4u
const char *cg_loss_reason_name(uint32_t reason);

typedef enum {
    CG_CLOSE_READY = 0,          /* every member watermark passed the window */
    CG_CLOSE_TIMEOUT,            /* receive-time timeout of the group */
    CG_CLOSE_FLUSH,              /* FLUSH / end of session */
    CG_CLOSE_OVERFLOW,           /* window table full under drop_oldest */
    CG_CLOSE_RESTART,            /* a group source started a new generation */
    CG_CLOSE_DISCONNECT,         /* the client disconnected without FLUSH */
    CG_CLOSE_COUNT
} cg_close_reason_t;

typedef struct {
    uint32_t type;            /* cg_event_type_t */
    uint32_t source_id;
    uint32_t group_id;        /* 0 = not an alignment event */
    uint32_t clock_domain_id;
    uint64_t session_id;
    uint64_t batch_id;
    uint64_t boot_id;
    uint64_t sequence;
    uint64_t capture_raw;
    uint64_t capture_ns;      /* common (QNX monotonic) scale; valid only if map_valid */
    uint64_t arrival_ns;      /* CLOCK_MONOTONIC on the monitor side */
    int64_t  age_ns;          /* CG_AGE_UNKNOWN if not computable */
    uint64_t ref_ns;          /* alignment window reference time */
    uint64_t value;           /* meaning depends on type (see comments above) */
    uint32_t map_valid;
    uint32_t uncertainty_ns;
    uint64_t window_id;       /* 0 = not tied to a window; else (session, group, window_id) is unique */
    uint32_t close_reason;    /* cg_close_reason_t; meaningful only when window_id != 0 */
    uint32_t reserved;
} cg_event_t;

typedef void (*cg_event_sink_fn)(void *ctx, const cg_event_t *ev);

/* One row of windows.csv: the single terminal record of a window. */
typedef struct {
    uint64_t session_id;
    uint64_t window_id;
    uint32_t group_id;
    uint32_t ref_source;
    uint64_t ref_ns;
    uint64_t ref_sequence;
    uint64_t ref_boot_id;
    uint64_t created_arrival_ns;
    uint64_t closed_arrival_ns;
    uint32_t status;          /* cg_window_status_t */
    uint32_t close_reason;    /* cg_close_reason_t */
    uint32_t members;
    uint32_t matched;
    uint32_t skew_valid;      /* 1 if every member matched: skew fields below are meaningful */
    uint32_t pressure;        /* legacy: 1 iff evidence_flags has LOSS or CONTRACT */
    uint64_t skew_ns;         /* nominal */
    uint64_t skew_lower_ns;   /* exact bounds for the interval model of the selected samples */
    uint64_t skew_upper_ns;
    uint32_t evidence;        /* cg_evidence_t */
    uint32_t verdict;         /* cg_verdict_t, contract max_skew of the group */
    uint32_t evidence_flags;  /* CG_EVF_* */
} cg_window_record_t;

typedef void (*cg_window_sink_fn)(void *ctx, const cg_window_record_t *w);

const char *cg_event_name(uint32_t type);
int cg_event_from_name(const char *name); /* -1 if unknown */
int cg_event_is_anomaly(uint32_t type);
const char *cg_window_status_name(uint32_t status);
const char *cg_close_reason_name(uint32_t reason);
const char *cg_evidence_name(uint32_t evidence);
const char *cg_verdict_name(uint32_t verdict);
/* The verdict is a function of measurement and evidence only (one rule for C, validators, oracle). */
uint32_t cg_window_verdict(uint32_t status, uint32_t evidence);

#endif /* CG_TYPES_H */
