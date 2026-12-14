#include "cg_scenario.h"
#include "cg_time.h"

int cg_batcher_init(cg_batcher_t *b, const cg_scenario_frame_t *frames, size_t count,
                    uint64_t batch_period_ns, uint32_t max_batch)
{
    b->frames = frames;
    b->count = count;
    b->next = 0;
    b->batch_period_ns = batch_period_ns;
    b->max_batch = max_batch;
    if (max_batch == 0u || max_batch > CG_MAX_BATCH) return -1;
    if (batch_period_ns > CG_HORIZON_LIMIT_NS) return -1;
    return 0;
}

cg_batch_status_t cg_batcher_next(cg_batcher_t *b, uint64_t *send_offset_ns,
                                  const cg_scenario_frame_t **out, size_t cap, size_t *n)
{
    uint64_t t;
    size_t taken = 0;
    const size_t limit = cap < b->max_batch ? cap : b->max_batch;

    *n = 0;
    if (b->next >= b->count) return CG_BATCH_EOF;
    if (limit == 0u) return CG_BATCH_RANGE_ERROR;
    t = b->frames[b->next].send_offset_ns;
    if (b->batch_period_ns > 0u && cg_u64_round_up(t, b->batch_period_ns, &t) != 0) return CG_BATCH_RANGE_ERROR;
    while (b->next < b->count && taken < limit && b->frames[b->next].send_offset_ns <= t) {
        out[taken++] = &b->frames[b->next++];
    }
    if (taken == 0u) return CG_BATCH_RANGE_ERROR; /* cannot happen when t >= frames[next].send_offset */
    *send_offset_ns = t;
    *n = taken;
    return CG_BATCH_READY;
}

cg_batch_status_t cg_batcher_next_due(cg_batcher_t *b, uint64_t now_offset_ns, size_t max_extra, uint64_t *send_offset_ns,
                                      const cg_scenario_frame_t **out, size_t cap, size_t *n, size_t *extra)
{
    const size_t limit = cap < b->max_batch ? cap : b->max_batch;
    cg_batch_status_t st;
    uint64_t t;

    *extra = 0;
    st = cg_batcher_next(b, send_offset_ns, out, cap, n);
    if (st != CG_BATCH_READY || now_offset_ns <= *send_offset_ns) return st;   /* on time: unchanged */
    /* behind the schedule: every later frame that is already due goes in the same message */
    while (b->next < b->count && *n < limit && *extra < max_extra && b->frames[b->next].send_offset_ns <= now_offset_ns) {
        out[(*n)++] = &b->frames[b->next++];
        ++*extra;
    }
    if (*extra > 0u) {
        /* the batch is sent no earlier than its last frame's own send instant */
        t = out[*n - 1u]->send_offset_ns;
        if (b->batch_period_ns > 0u && cg_u64_round_up(t, b->batch_period_ns, &t) != 0) return CG_BATCH_RANGE_ERROR;
        if (t > *send_offset_ns) *send_offset_ns = t;
    }
    return st;
}

void cg_catch_up_init(cg_catch_up_window_t *w, uint32_t max)
{
    w->window = max > 0u ? 1u : 0u;
    w->threshold = max;
    w->max = max;
    w->busy = 0;
}

void cg_catch_up_on_reply(cg_catch_up_window_t *w, int busy)
{
    if (busy) {
        /* multiplicative decrease: back to the plain schedule, remember half of what was too much */
        w->busy++;
        w->threshold = w->window / 2u > 0u ? w->window / 2u : 1u;
        w->window = 0u;
        return;
    }
    if (w->window < w->threshold) w->window = w->window == 0u ? 1u : w->window * 2u; /* doubling phase */
    else w->window++;                                                                  /* additive phase */
    if (w->window > w->max) w->window = w->max;
}
