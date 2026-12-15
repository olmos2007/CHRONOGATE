/* Run configuration shared by cg_monitor, cg_replay and the host tools.
 * File format: INI-like, see config/demo.conf. Parsed once at startup, never in the hot path. */
#ifndef CG_CONFIG_H
#define CG_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "cg_clock.h"
#include "cg_types.h"

typedef enum {
    CG_OVERFLOW_BACKPRESSURE = 0, /* adaptive: reclaim expired unneeded samples, otherwise BUSY */
    CG_OVERFLOW_DROP_OLDEST = 1,  /* batch accepted, oldest buffered sample evicted + QUEUE_OVERFLOW */
    CG_OVERFLOW_STRICT_BACKPRESSURE = 2 /* no pressure eviction, whole batch refused with BUSY */
} cg_overflow_policy_t;

typedef struct {
    uint32_t id;
    char     name[CG_NAME_MAX];
    uint32_t domain_id;
    uint32_t sequence_bits;       /* 8, 16, 32, 64 */
    uint32_t reorder_window;      /* packets, 1..64 */
    uint64_t max_age_ns;          /* 0 = disabled */
    uint64_t max_lateness_ns;     /* watermark = latest capture - max_lateness */
    uint64_t retention_ns;        /* hard bound on buffered history */
    uint64_t silence_timeout_ns;  /* receive-time; 0 = disabled */
    uint64_t first_arrival_timeout_ns; /* from session start; 0 = disabled */
    int      first_arrival_set;   /* if 0, first_arrival_timeout = silence_timeout */
    /* Age consistency (docs/age_check.md), off when age_band_ns == 0: the first age_learn mapped frames
     * learn the floor of age = arrival - capture; after that every frame's stamp uncertainty grows by
     * |age - floor| + age_band (the declared spread of the transport latency). */
    uint64_t age_band_ns;
    uint32_t age_learn;           /* 0 = CG_AGE_LEARN_DEFAULT */
    /* simulator-only fields */
    double   rate_hz;
    int      rate_declared; /* explicit configuration, not a measured rate */
    uint64_t phase_ns;
    uint64_t latency_ns;
    uint64_t jitter_ns;
    uint64_t start_seq;
    uint64_t boot_id;
    uint32_t timestamp_uncertainty_ns;
} cg_source_config_t;

typedef struct {
    uint32_t id;
    uint32_t reference_source;
    uint32_t member_count;
    uint32_t member_source[CG_MAX_GROUP_MEMBERS];
    uint64_t member_tolerance_ns[CG_MAX_GROUP_MEMBERS];
    uint64_t max_skew_ns;
    uint64_t timeout_ns;          /* receive-time timeout of a pending window */
} cg_group_config_t;

typedef enum {
    CG_FAULT_DROP = 0,      /* omit `count` frames starting at index `at` */
    CG_FAULT_DUPLICATE,     /* resend frame `at` once */
    CG_FAULT_DELAY,         /* add `value` ns transport delay to frames at..at+count-1 */
    CG_FAULT_REORDER,       /* swap send times of frames at and at+1 */
    CG_FAULT_RESTART,       /* from frame `at`: boot_id = new_boot_id, sequence restarts at restart_seq */
    CG_FAULT_SKEW,          /* add `value` ns error to capture time of frames at..at+count-1 */
    CG_FAULT_KIND_COUNT
} cg_fault_kind_t;

typedef struct {
    uint32_t id;
    cg_fault_kind_t kind;
    uint32_t source_id;
    uint64_t at;
    uint64_t count;
    int64_t  value_ns;
    uint64_t new_boot_id;
    uint64_t restart_seq;
} cg_fault_config_t;

#define CG_CONFIG_SCHEMA 1u
#define CG_AGE_LEARN_DEFAULT 20u        /* frames that learn the age floor when age_learn is not set */
#define CG_AGE_BAND_MAX_NS 10000000000u  /* 10 s */

typedef struct {
    /* [monitor] */
    uint32_t config_schema;       /* must be CG_CONFIG_SCHEMA */
    char     service_name[CG_NAME_MAX];
    uint64_t tick_ns;
    cg_overflow_policy_t overflow_policy;
    uint32_t max_mapping_uncertainty_ns; /* 0 = no limit */
    uint64_t drain_budget_ns;     /* P0-08: a log drain longer than this is counted (0 = not checked) */
    /* [scenario] */
    uint64_t duration_ns;
    uint64_t seed;
    uint64_t max_horizon_ns;   /* every send/capture offset must lie within it (<= 30 days) */

    uint32_t domain_count;
    cg_clock_domain_t domains[CG_MAX_DOMAINS];
    uint32_t source_count;
    cg_source_config_t sources[CG_MAX_SOURCES];
    uint32_t group_count;
    cg_group_config_t groups[CG_MAX_GROUPS];
    uint32_t fault_count;
    cg_fault_config_t faults[CG_MAX_FAULTS];
} cg_config_t;

void cg_config_defaults(cg_config_t *cfg);
/* Both return 0 on success; on failure write a human-readable message into err. */
int cg_config_parse_string(const char *text, cg_config_t *cfg, char *err, size_t errlen);
int cg_config_load(const char *path, cg_config_t *cfg, char *err, size_t errlen);
int cg_config_validate(const cg_config_t *cfg, char *err, size_t errlen);

/* Retention envelope of a group member (V3.3 stage C, S32-01). While no window needs them, member
 * samples stay buffered until they fall behind latest - retention; samples within a pending window's
 * tolerance stay longer. The design need is
 *     need = ceil(rate_hz x (retention + tolerance)) + CG_ENVELOPE_RESERVE
 * slots of the member's CG_SOURCE_BUFFER_CAPACITY. It is a declared design envelope, not a measured
 * rate: strict_backpressure refuses a configuration whose envelope is EXCEEDED or UNDECLARED (it must
 * not evict, so an undeclared or too large envelope means a stopped run); the other policies run and
 * report it (their losses are recorded in the loss ledger). */
#define CG_ENVELOPE_RESERVE 2u
typedef enum {
    CG_ENVELOPE_VERIFIED = 0,   /* every member's need fits its buffer */
    CG_ENVELOPE_UNDECLARED,     /* some member has no rate_hz: the envelope cannot be checked */
    CG_ENVELOPE_EXCEEDED,       /* some member needs more than its buffer */
    CG_ENVELOPE_STATUS_COUNT
} cg_envelope_status_t;
typedef struct {
    uint32_t group_id;
    uint32_t source_id;
    cg_envelope_status_t status;
    uint64_t need;              /* slots; 0 if UNDECLARED */
} cg_envelope_member_t;
typedef struct {
    cg_envelope_status_t status; /* worst member: EXCEEDED > UNDECLARED > VERIFIED */
    uint32_t count;
    cg_envelope_member_t members[CG_MAX_GROUPS * CG_MAX_GROUP_MEMBERS];
} cg_envelope_t;
void cg_config_envelope(const cg_config_t *cfg, cg_envelope_t *out);
const char *cg_envelope_status_name(cg_envelope_status_t s);
/* Prints one line per member whose envelope is not VERIFIED (prefix e.g. "CHRONOGATE"); returns the
 * overall status. Used by the monitor and the host simulator before the run starts. */
cg_envelope_status_t cg_config_report_envelope(const cg_config_t *cfg, const char *prefix, void *stream);

const cg_source_config_t *cg_config_find_source(const cg_config_t *cfg, uint32_t id);
const cg_clock_domain_t *cg_config_find_domain(const cg_config_t *cfg, uint32_t id);
const char *cg_fault_kind_name(cg_fault_kind_t kind);
/* first_arrival_timeout with the default applied */
uint64_t cg_source_first_arrival_timeout(const cg_source_config_t *s);

/* Canonical digest of the EFFECTIVE configuration (Swiss-clock P0-10): SHA-256 over a fixed-order
 * text rendering of every parsed field (defaults applied, doubles by their IEEE-754 bit pattern),
 * so comments, spacing, key order and number spelling do not matter, but every value does.
 * Both processes compute it; HELLO carries the client's, the server refuses a different one. */
#define CG_CONFIG_DIGEST_BYTES 32u
void cg_config_digest(const cg_config_t *cfg, uint8_t out[CG_CONFIG_DIGEST_BYTES]);

/* "5ms", "250us", "2s", "100ns", "1500" (ns). Returns 0 on success. */
int cg_parse_duration_ns(const char *text, uint64_t *out);
int cg_parse_signed_duration_ns(const char *text, int64_t *out);

#endif /* CG_CONFIG_H */
