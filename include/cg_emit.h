/* Internal helper: stamps session/batch on events, counts them and forwards to the sink. */
#ifndef CG_EMIT_H
#define CG_EMIT_H

#include <string.h>

#include "cg_types.h"

typedef struct {
    cg_event_sink_fn fn;
    void    *ctx;
    cg_window_sink_fn wfn;   /* optional: terminal window records (windows.csv) */
    void    *wctx;
    uint64_t session_id;
    uint64_t batch_id;
    uint64_t events;
    uint64_t anomalies;
    uint64_t windows;
} cg_emitter_t;

static inline void cg_event_init(cg_event_t *ev, cg_event_type_t type)
{
    memset(ev, 0, sizeof(*ev));
    ev->type = (uint32_t)type;
    ev->age_ns = CG_AGE_UNKNOWN;
}

static inline void cg_emit(cg_emitter_t *em, cg_event_t *ev)
{
    ev->session_id = em->session_id;
    ev->batch_id = em->batch_id;
    em->events++;
    if (cg_event_is_anomaly(ev->type)) em->anomalies++;
    if (em->fn != NULL) em->fn(em->ctx, ev);
}

static inline void cg_emit_window(cg_emitter_t *em, cg_window_record_t *w)
{
    w->session_id = em->session_id;
    em->windows++;
    if (em->wfn != NULL) em->wfn(em->wctx, w);
}

#endif /* CG_EMIT_H */
