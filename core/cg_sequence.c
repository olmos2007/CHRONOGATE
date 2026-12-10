#include "cg_sequence.h"
#include "cg_types.h"

#include <stddef.h>

static unsigned popcount64(uint64_t v)
{
    unsigned n = 0;
    while (v != 0u) {
        v &= v - 1u;
        ++n;
    }
    return n;
}

static int width_ok(unsigned bits)
{
    return bits == 8u || bits == 16u || bits == 32u || bits == 64u;
}

static uint64_t width_mask(unsigned bits)
{
    return bits == 64u ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
}

cg_seq_result_t cg_seq_classify(unsigned bits, uint64_t previous_high_water,
                                uint64_t current, uint64_t *missing_count)
{
    uint64_t mask;
    uint64_t half;
    uint64_t delta;

    if (missing_count == NULL || !width_ok(bits)) return CG_SEQ_INVALID_ARGUMENT;
    *missing_count = 0;
    mask = width_mask(bits);
    if (previous_high_water > mask || current > mask) return CG_SEQ_INVALID_ARGUMENT;
    half = UINT64_C(1) << (bits - 1u);

    delta = (current - previous_high_water) & mask; /* unsigned: defined wrap */
    if (delta == 0u) return CG_SEQ_DUPLICATE;
    if (delta == 1u) return CG_SEQ_IN_ORDER;
    if (delta == half) return CG_SEQ_AMBIGUOUS;
    if (delta < half) {
        *missing_count = delta - 1u;
        return CG_SEQ_GAP_PENDING;
    }
    return CG_SEQ_OUT_OF_ORDER;
}

cg_seq_result_t cg_check_sequence16(uint16_t previous_high_water, uint16_t current,
                                    uint16_t *missing_count)
{
    uint64_t m = 0;
    cg_seq_result_t r;
    if (missing_count == NULL) return CG_SEQ_INVALID_ARGUMENT;
    r = cg_seq_classify(16u, previous_high_water, current, &m);
    *missing_count = (uint16_t)m;
    return r;
}

cg_seq_result_t cg_check_sequence8(uint8_t previous_high_water, uint8_t current,
                                   uint8_t *missing_count)
{
    uint64_t m = 0;
    cg_seq_result_t r;
    if (missing_count == NULL) return CG_SEQ_INVALID_ARGUMENT;
    r = cg_seq_classify(8u, previous_high_water, current, &m);
    *missing_count = (uint8_t)m;
    return r;
}

int cg_seq_tracker_init(cg_seq_tracker_t *t, unsigned bits, unsigned window)
{
    if (t == NULL || !width_ok(bits)) return -1;
    if (window == 0u || window > CG_SEQ_MAX_REORDER_WINDOW) return -1;
    t->bits = bits;
    t->window = window;
    t->mask = width_mask(bits);
    t->half = UINT64_C(1) << (bits - 1u);
    if ((uint64_t)window >= t->half) return -1;
    t->has_first = 0;
    t->boot_id = 0;
    t->high_water = 0;
    t->received = 0;
    t->tracked = 0;
    t->pending_missing = 0;
    t->confirmed_total = 0;
    return 0;
}

static uint64_t window_mask(const cg_seq_tracker_t *t)
{
    return t->window >= 64u ? UINT64_MAX : ((UINT64_C(1) << t->window) - 1u);
}

uint64_t cg_seq_tracker_confirm_all(cg_seq_tracker_t *t)
{
    uint64_t c = t->pending_missing;
    t->tracked &= t->received; /* confirmed numbers are no longer fillable */
    t->pending_missing = 0;
    t->confirmed_total += c;
    return c;
}

static void start_session(cg_seq_tracker_t *t, uint64_t boot_id, uint64_t sequence)
{
    t->has_first = 1;
    t->boot_id = boot_id;
    t->high_water = sequence;
    t->received = 1u;
    t->tracked = 1u;
    t->pending_missing = 0;
}

cg_seq_update_t cg_seq_tracker_update(cg_seq_tracker_t *t, uint64_t boot_id, uint64_t sequence)
{
    cg_seq_update_t u = { CG_SEQT_FIRST, 0u, 0u };
    uint64_t missing = 0;
    cg_seq_result_t r;

    if (sequence > t->mask) {
        u.outcome = CG_SEQT_OUT_OF_RANGE;
        return u;
    }
    if (!t->has_first) {
        start_session(t, boot_id, sequence);
        return u;
    }
    if (boot_id < t->boot_id) {
        u.outcome = CG_SEQT_STALE_EPOCH; /* any older generation: refused, the epoch never rolls back */
        return u;
    }
    if (boot_id > t->boot_id) {
        u.outcome = CG_SEQT_RESTART;
        u.confirmed = cg_seq_tracker_confirm_all(t);
        start_session(t, boot_id, sequence);
        return u;
    }

    r = cg_seq_classify(t->bits, t->high_water, sequence, &missing);
    switch (r) {
    case CG_SEQ_DUPLICATE:
        u.outcome = CG_SEQT_DUPLICATE;
        return u;
    case CG_SEQ_AMBIGUOUS:
        u.outcome = CG_SEQT_AMBIGUOUS;
        return u;
    case CG_SEQ_IN_ORDER:
    case CG_SEQ_GAP_PENDING: {
        const uint64_t d = missing + 1u;
        const uint64_t wmask = window_mask(t);
        const uint64_t old_pending = t->pending_missing;
        uint64_t new_pending;
        if (d >= 64u) {
            t->received = 0;
            t->tracked = 0;
        } else {
            t->received <<= d;
            t->tracked <<= d;
        }
        t->tracked |= (d >= 64u) ? UINT64_MAX : ((UINT64_C(1) << d) - 1u);
        t->tracked &= wmask;
        t->received = (t->received | 1u) & wmask;
        new_pending = popcount64(t->tracked & ~t->received);
        u.confirmed = old_pending + (d - 1u) - new_pending;
        t->confirmed_total += u.confirmed;
        t->pending_missing = new_pending;
        t->high_water = sequence;
        u.outcome = (d == 1u) ? CG_SEQT_IN_ORDER : CG_SEQT_GAP;
        u.missing = d - 1u;
        return u;
    }
    case CG_SEQ_OUT_OF_ORDER: {
        const uint64_t back = (t->high_water - sequence) & t->mask;
        if (back < (uint64_t)t->window && ((t->tracked >> back) & 1u) != 0u) {
            if (((t->received >> back) & 1u) != 0u) {
                u.outcome = CG_SEQT_DUPLICATE;
            } else {
                t->received |= UINT64_C(1) << back;
                t->pending_missing -= 1u;
                u.outcome = CG_SEQT_REORDERED;
            }
        } else {
            u.outcome = CG_SEQT_STALE;
        }
        return u;
    }
    case CG_SEQ_FIRST:
    case CG_SEQ_INVALID_ARGUMENT:
    default:
        u.outcome = CG_SEQT_OUT_OF_RANGE;
        return u;
    }
}
