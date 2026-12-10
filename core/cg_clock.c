#include "cg_clock.h"
#include "cg_time.h"

#include <stddef.h>

int cg_mul_div_u64(uint64_t a, uint64_t num, uint64_t den, uint64_t *out)
{
    uint64_t q;
    uint64_t r;
    uint64_t hi;
    uint64_t lo;

    if (out == NULL || den == 0u) return -1;
    q = a / den;
    r = a % den;
    if (num != 0u && q > UINT64_MAX / num) return -1;
    hi = q * num;
    if (num != 0u && r > UINT64_MAX / num) return -1; /* r < den, so this only trips for huge den*num */
    lo = (r * num) / den;
    if (hi > UINT64_MAX - lo) return -1;
    *out = hi + lo;
    return 0;
}

cg_map_status_t cg_clock_map(const cg_clock_domain_t *domain, uint64_t raw,
                             uint32_t frame_uncertainty_ns, uint32_t max_uncertainty_ns,
                             uint64_t *out_ns, uint32_t *out_uncertainty_ns)
{
    uint64_t ns = 0;
    uint64_t unc;

    if (out_ns == NULL || out_uncertainty_ns == NULL) return CG_MAP_UNKNOWN_DOMAIN;
    *out_ns = 0;
    *out_uncertainty_ns = 0;
    if (domain == NULL || domain->kind == CG_CLOCK_UNKNOWN) return CG_MAP_UNKNOWN_DOMAIN;

    if (domain->kind == CG_CLOCK_MONOTONIC) {
        ns = raw;
    } else if (domain->kind == CG_CLOCK_LINEAR) {
        uint64_t scaled;
        if (domain->scale_num == 0u || domain->scale_den == 0u) return CG_MAP_UNKNOWN_DOMAIN;
        if (cg_mul_div_u64(raw, domain->scale_num, domain->scale_den, &scaled) != 0) return CG_MAP_OVERFLOW;
        if (cg_u64_add_signed(scaled, domain->offset_ns, &ns) != 0) return CG_MAP_OVERFLOW;
    } else {
        return CG_MAP_UNKNOWN_DOMAIN;
    }

    unc = (uint64_t)domain->uncertainty_ns + (uint64_t)frame_uncertainty_ns;
    if (unc > UINT32_MAX) unc = UINT32_MAX;
    *out_ns = ns;
    *out_uncertainty_ns = (uint32_t)unc;
    if (max_uncertainty_ns != 0u && unc > max_uncertainty_ns) return CG_MAP_UNCERTAIN;
    return CG_MAP_OK;
}

int cg_clock_raw_from_common(const cg_clock_domain_t *domain, uint64_t common_ns, uint64_t *raw_out)
{
    uint64_t shifted;
    if (domain == NULL || raw_out == NULL) return -1;
    if (domain->kind == CG_CLOCK_MONOTONIC) {
        *raw_out = common_ns;
        return 0;
    }
    if (domain->kind != CG_CLOCK_LINEAR || domain->scale_num == 0u || domain->scale_den == 0u) return -1;
    /* raw = (common - offset) * den / num */
    if (domain->offset_ns == INT64_MIN) return -1;
    if (cg_u64_add_signed(common_ns, -domain->offset_ns, &shifted) != 0) return -1;
    return cg_mul_div_u64(shifted, domain->scale_den, domain->scale_num, raw_out);
}
