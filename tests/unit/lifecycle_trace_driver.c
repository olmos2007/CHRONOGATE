/* V3.3 B5: host-only trace driver for the multi-window lifecycle reference model
 * (tests/tools/lifecycle_reference.py). Drives the Alignment API exactly as cg_core does per batch:
 * expire(now); references and members in order, members reserved against the batch's references
 * that will open a window; poll(now). No production clock mapping, no admission (capacity pressure
 * is resolved inside the group by the victim order).
 *
 * Input, one case after another (whitespace separated):
 *   G tau1 tau2 lat1 lat2 ret1 ret2 ref_lat timeout max_skew reclaim   new case, 2 members (sources 1, 2), reference 3
 *   B now                       begin a batch at receive time now (expire)
 *   R t unc                     reference sample
 *   M k t unc                   sample of member k (1 or 2)
 *   P                           end of batch: poll(now)
 *   F now force                 poll(now) with force 0 none, 1 flush, 2 disconnect
 *   END                         end of case: print the window records
 * Output per case: one line per window record
 *   W id ref reason closed_arrival status matched skew_valid skew lower upper flags evidence
 * then "S lost_RET lost_EVI lost_OVF lost_CON merges ref_contract pending_overflow" and "END". */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "cg_alignment.h"

#define MAXB 64

static cg_align_group_t group;
static unsigned pending_overflow;

static void wsink(void *ctx, const cg_window_record_t *w)
{
    (void)ctx;
    printf("W %" PRIu64 " %" PRIu64 " %u %" PRIu64 " %u %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %u %u\n",
           w->window_id, w->ref_ns, w->close_reason, w->closed_arrival_ns, w->status, w->matched, w->skew_valid,
           w->skew_ns, w->skew_lower_ns, w->skew_upper_ns, w->evidence_flags, w->evidence);
}

static void esink(void *ctx, const cg_event_t *e)
{
    (void)ctx;
    if (e->type == CG_EV_QUEUE_OVERFLOW && e->source_id == group.reference_source) pending_overflow++;
}

typedef struct { char kind; unsigned k; uint64_t t; unsigned unc; } op_t;

int main(void)
{
    char tok[16];
    cg_emitter_t em;
    op_t ops[MAXB];
    unsigned n_ops = 0, in_batch = 0;
    uint64_t now = 0, seq = 0;
    memset(&em, 0, sizeof(em));
    em.wfn = wsink;
    em.fn = esink;
    em.session_id = 1;
    while (scanf("%15s", tok) == 1) {
        if (strcmp(tok, "G") == 0) {
            uint64_t tau[2], lat[2], ret[2], ref_lat, timeout, skew;
            unsigned reclaim;
            if (scanf("%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
                      " %" SCNu64 " %u", &tau[0], &tau[1], &lat[0], &lat[1], &ret[0], &ret[1], &ref_lat, &timeout,
                      &skew, &reclaim) != 10) return 2;
            memset(&group, 0, sizeof(group));
            group.group_id = 1; group.reference_source = 3; group.member_count = 2;
            group.timeout_ns = timeout; group.max_skew_ns = skew; group.next_window_id = 1;
            group.ref_max_lateness_ns = ref_lat; group.reclaim_on_full = reclaim != 0u;
            for (unsigned m = 0; m < 2u; ++m) {
                group.members[m].source_id = m + 1u;
                group.members[m].tolerance_ns = tau[m];
                group.members[m].max_lateness_ns = lat[m];
                group.members[m].retention_ns = ret[m];
            }
            pending_overflow = 0;
            seq = 0;
        } else if (strcmp(tok, "B") == 0) {
            if (scanf("%" SCNu64, &now) != 1 || in_batch) return 2;
            cg_align_expire(&group, now, &em);
            in_batch = 1;
            n_ops = 0;
        } else if (strcmp(tok, "R") == 0 || strcmp(tok, "M") == 0) {
            op_t *o;
            if (!in_batch || n_ops >= MAXB) return 2;
            o = &ops[n_ops++];
            o->kind = tok[0];
            o->k = 0;
            if (o->kind == 'M' && (scanf("%u", &o->k) != 1 || o->k < 1u || o->k > 2u)) return 2;
            if (scanf("%" SCNu64 " %u", &o->t, &o->unc) != 2) return 2;
        } else if (strcmp(tok, "P") == 0) {
            uint64_t refs[MAXB];
            uint32_t n_refs = 0;
            if (!in_batch) return 2;
            /* as batch_fits: only references that will open a window reserve */
            for (unsigned i = 0; i < n_ops; ++i) {
                if (ops[i].kind != 'R' || !cg_align_opens_window(&group, ops[i].t)) continue;
                int dup = 0;
                for (uint32_t j = 0; j < n_refs; ++j) dup |= refs[j] == ops[i].t;
                if (!dup) refs[n_refs++] = ops[i].t;
            }
            for (unsigned i = 0; i < n_ops; ++i) {
                cg_sample_t s;
                memset(&s, 0, sizeof(s));
                s.t_ns = ops[i].t; s.unc_ns = ops[i].unc; s.arrival_ns = now; s.sequence = seq++; s.boot_id = 1;
                if (ops[i].kind == 'R') cg_align_add_reference(&group, &s, &em);
                else cg_align_add_member_reserved(&group, (int)ops[i].k - 1, &s, now, &em, refs, n_refs);
            }
            (void)cg_align_poll(&group, now, CG_ALIGN_POLL, &em);
            in_batch = 0;
        } else if (strcmp(tok, "F") == 0) {
            unsigned force;
            if (scanf("%" SCNu64 " %u", &now, &force) != 2 || in_batch || force > 2u) return 2;
            (void)cg_align_poll(&group, now, force == 0u ? CG_ALIGN_POLL : force == 1u ? CG_ALIGN_FORCE_FLUSH
                                                                         : CG_ALIGN_FORCE_DISCONNECT, &em);
        } else if (strcmp(tok, "END") == 0) {
            printf("S %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %u\nEND\n",
                   group.samples_lost[CG_LOSS_RETENTION], group.samples_lost[CG_LOSS_EVICTED],
                   group.samples_lost[CG_LOSS_OVERFLOW], group.samples_lost[CG_LOSS_CONTRACT], group.ledger_merges,
                   group.ref_contract_violations, pending_overflow);
            fflush(stdout);
        } else {
            return 2;
        }
    }
    return 0;
}
