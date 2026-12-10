/* Shared helpers for core-level tests: event collector and frame builder. */
#ifndef CG_TEST_UTIL_H
#define CG_TEST_UTIL_H

#include <stdio.h>
#include <string.h>

#include "cg_config.h"
#include "cg_core.h"
#include "cg_protocol.h"
#include "cg_types.h"

#define MS (UINT64_C(1000000))
#define T0 (UINT64_C(1000000000)) /* 1 s: keep test times away from zero */

#define COLLECT_MAX 20000u

typedef struct {
    cg_event_t ev[COLLECT_MAX];
    uint32_t n;
    uint32_t by_type[CG_EV_COUNT];
} collector_t;

static inline void collector_sink(void *ctx, const cg_event_t *ev)
{
    collector_t *c = (collector_t *)ctx;
    if (ev->type < (uint32_t)CG_EV_COUNT) c->by_type[ev->type]++;
    if (c->n < COLLECT_MAX) c->ev[c->n++] = *ev;
}

static inline void collector_reset(collector_t *c)
{
    memset(c, 0, sizeof(*c));
}

static inline const cg_event_t *collector_find(const collector_t *c, uint32_t type, uint32_t source_id, uint64_t ref_ns)
{
    for (uint32_t i = 0; i < c->n; ++i) {
        const cg_event_t *e = &c->ev[i];
        if (e->type == type && (source_id == 0u || e->source_id == source_id) && (ref_ns == 0u || e->ref_ns == ref_ns)) return e;
    }
    return NULL;
}

static inline cg_frame_wire_t mkframe(uint32_t src, uint32_t dom, uint64_t boot, uint64_t seq, uint64_t capture)
{
    cg_frame_wire_t f;
    memset(&f, 0, sizeof(f));
    f.source_id = src;
    f.clock_domain_id = dom;
    f.source_boot_id = boot;
    f.sequence = seq;
    f.capture_timestamp_raw = capture;
    return f;
}

static inline int load_config_or_die(const char *text, cg_config_t *cfg)
{
    char err[256];
    if (cg_config_parse_string(text, cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "config error: %s\n", err);
        return -1;
    }
    return 0;
}

/* IMU 100 Hz, Radar 20 Hz, GPS 10 Hz, all on QNX monotonic; GPS is the reference. */
static const char *const k_three_sensor_config =
    "[monitor]\n"
    "config_schema = 1\n"
    "tick = 50ms\n"
    "[domain 1]\n"
    "kind = monotonic\n"
    "[domain 9]\n"
    "kind = unknown\n"
    "[source 1]\n"
    "name = IMU\n"
    "domain = 1\n"
    "reorder_window = 64\n"
    "max_lateness = 20ms\n"
    "silence_timeout = 500ms\n"
    "[source 2]\n"
    "name = RADAR\n"
    "domain = 1\n"
    "max_lateness = 20ms\n"
    "silence_timeout = 500ms\n"
    "[source 3]\n"
    "name = GPS\n"
    "domain = 1\n"
    "silence_timeout = 0\n"
    "[source 4]\n"
    "name = CAM\n"
    "domain = 9\n"
    "[group 1]\n"
    "reference = 3\n"
    "members = 1@5ms, 2@30ms\n"
    "max_skew = 20ms\n"
    "timeout = 300ms\n";

#endif /* CG_TEST_UTIL_H */
