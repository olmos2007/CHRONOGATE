#include "cg_types.h"

#include <string.h>

static const char *const k_names[CG_EV_COUNT] = {
    "ACCEPT",
    "DUPLICATE",
    "GAP_PENDING",
    "GAP_CONFIRMED",
    "REORDERED",
    "STALE_SEQUENCE",
    "SEQ_AMBIGUOUS",
    "SOURCE_RESTART",
    "CLOCK_DOMAIN_UNKNOWN",
    "CLOCK_MAPPING_UNCERTAIN",
    "FUTURE_TIMESTAMP",
    "AGE_EXCEEDED",
    "LATE_SAMPLE",
    "QUEUE_OVERFLOW",
    "ALIGN_OK",
    "SKEW_EXCEEDED",
    "ALIGN_INCOMPLETE",
    "MISSING_SAMPLE",
    "NO_MATCH_IN_WINDOW",
    "WINDOW_TIMEOUT",
    "SOURCE_SILENT",
    "UNKNOWN_SOURCE",
    "INVALID_FRAME",
    "CLIENT_DISCONNECTED",
    "BACKPRESSURE",
    "SOURCE_NEVER_SEEN",
    "SOURCE_RECOVERED",
    "CLOCK_DOMAIN_MISMATCH",
    "AGE_UNCERTAIN",
    "SKEW_UNCERTAIN",
    "STALE_EPOCH",
    "WINDOW_ABORTED",
    "MEMBER_NOT_READY",
    "SAMPLE_EVICTED",
};

_Static_assert(sizeof(k_names) / sizeof(k_names[0]) == CG_EV_COUNT, "event name table out of sync");

const char *cg_event_name(uint32_t type)
{
    if (type >= (uint32_t)CG_EV_COUNT) return "UNKNOWN_EVENT";
    return k_names[type];
}

int cg_event_from_name(const char *name)
{
    if (name == NULL) return -1;
    for (int i = 0; i < (int)CG_EV_COUNT; ++i) {
        if (strcmp(name, k_names[i]) == 0) return i;
    }
    return -1;
}

static const char *const k_status_names[CG_WSTATUS_COUNT] = {
    "OK", "SKEW_EXCEEDED", "SKEW_UNCERTAIN", "INCOMPLETE", "ABORTED"
};
_Static_assert(sizeof(k_status_names) / sizeof(k_status_names[0]) == CG_WSTATUS_COUNT, "status names out of sync");

static const char *const k_reason_names[CG_CLOSE_COUNT] = {
    "READY", "TIMEOUT", "FLUSH", "OVERFLOW", "RESTART", "DISCONNECT"
};
_Static_assert(sizeof(k_reason_names) / sizeof(k_reason_names[0]) == CG_CLOSE_COUNT, "reason names out of sync");

const char *cg_window_status_name(uint32_t status)
{
    return status < (uint32_t)CG_WSTATUS_COUNT ? k_status_names[status] : "UNKNOWN";
}

const char *cg_close_reason_name(uint32_t reason)
{
    return reason < (uint32_t)CG_CLOSE_COUNT ? k_reason_names[reason] : "UNKNOWN";
}

int cg_event_is_anomaly(uint32_t type)
{
    switch (type) {
    case CG_EV_ACCEPT:
    case CG_EV_ALIGN_OK:
    case CG_EV_SOURCE_RECOVERED: /* a return to normal, not an anomaly */
        return 0;
    default:
        return type < (uint32_t)CG_EV_COUNT;
    }
}
