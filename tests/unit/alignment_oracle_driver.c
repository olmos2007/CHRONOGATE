/* Host-only differential driver: accepts bounded synthetic cases from the Python oracle.
 * Direct Alignment API; intentionally no scenario generator or production clock mapping. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "cg_alignment.h"

static cg_align_group_t group;
static cg_window_record_t record;
static unsigned records;
static void sink(void *ctx, const cg_window_record_t *w)
{
    (void)ctx; record = *w; ++records;
}
int main(void)
{
    unsigned n, ref_unc;
    uint64_t ref, tol, skew;
    int rc;
    while ((rc = scanf("%" SCNu64 " %u %" SCNu64 " %" SCNu64 " %u", &ref, &ref_unc, &tol, &skew, &n)) == 5) {
        cg_emitter_t em = {0};
        cg_sample_t rs = {0};
        if (n > 32u) return 2;
        memset(&group, 0, sizeof(group));
        group.group_id = 1; group.reference_source = 3; group.member_count = 2;
        group.timeout_ns = 100; group.max_skew_ns = skew; group.next_window_id = 1;
        for (unsigned m = 0; m < 2u; ++m) {
            group.members[m].source_id = m + 1u;
            group.members[m].retention_ns = UINT64_MAX;
            group.members[m].max_lateness_ns = UINT64_MAX;
            group.members[m].tolerance_ns = tol;
        }
        records = 0; em.wfn = sink; em.session_id = 1;
        rs.t_ns = ref; rs.unc_ns = ref_unc; rs.arrival_ns = 10;
        cg_align_add_reference(&group, &rs, &em);
        for (unsigned i = 0; i < n; ++i) {
            unsigned member, unc;
            uint64_t t;
            if (scanf("%u %" SCNu64 " %u", &member, &t, &unc) != 3 || member >= 2u) return 2;
            cg_sample_t s = {0}; s.t_ns = t; s.unc_ns = unc; s.arrival_ns = 20; s.sequence = i;
            cg_align_add_member(&group, (int)member, &s, 20, &em);
        }
        cg_align_expire(&group, 109, &em);
        if (records != 0u) return 3;
        cg_align_expire(&group, 110, &em);
        cg_align_expire(&group, 111, &em);
        if (records != 1u || group.pending_count || group.windows_closed != 1u || group.windows_timed_out != 1u) return 3;
        printf("%u %u %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", record.status, record.close_reason, record.matched, record.skew_valid, record.skew_ns, record.skew_lower_ns, record.skew_upper_ns);
    }
    return rc == EOF ? 0 : 2;
}
