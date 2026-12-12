/* Clock domains: map a source timestamp into the common scale (QNX CLOCK_MONOTONIC, ns).
 *   MONOTONIC : the source already stamps with the monitor's CLOCK_MONOTONIC (same host).
 *   LINEAR    : t_common = raw * scale_num / scale_den + offset_ns  (a_s = num/den, b_s = offset)
 *   UNKNOWN   : no mapping; age and skew are never computed. */
#ifndef CG_CLOCK_H
#define CG_CLOCK_H

#include <stdint.h>

typedef enum {
    CG_CLOCK_UNKNOWN = 0,
    CG_CLOCK_MONOTONIC = 1,
    CG_CLOCK_LINEAR = 2
} cg_clock_kind_t;

typedef struct {
    uint32_t id;
    cg_clock_kind_t kind;
    uint64_t scale_num;      /* LINEAR only, > 0 */
    uint64_t scale_den;      /* LINEAR only, > 0 */
    int64_t  offset_ns;      /* LINEAR only */
    uint32_t uncertainty_ns; /* mapping uncertainty, added to the frame's own */
    uint32_t mapping_version;
} cg_clock_domain_t;

typedef enum {
    CG_MAP_OK = 0,
    CG_MAP_UNKNOWN_DOMAIN,
    CG_MAP_UNCERTAIN,   /* out_ns is filled, but uncertainty exceeds the limit */
    CG_MAP_OVERFLOW
} cg_map_status_t;

/* max_uncertainty_ns == 0 disables the uncertainty limit. */
cg_map_status_t cg_clock_map(const cg_clock_domain_t *domain, uint64_t raw,
                             uint32_t frame_uncertainty_ns, uint32_t max_uncertainty_ns,
                             uint64_t *out_ns, uint32_t *out_uncertainty_ns);

/* Inverse mapping used by the replay client to synthesise raw timestamps.
 * Returns 0 on success, -1 for UNKNOWN domains or overflow. */
int cg_clock_raw_from_common(const cg_clock_domain_t *domain, uint64_t common_ns,
                             uint64_t *raw_out);

/* Overflow-checked (a * num) / den for unsigned 64-bit values. Returns 0 on success. */
int cg_mul_div_u64(uint64_t a, uint64_t num, uint64_t den, uint64_t *out);

#endif /* CG_CLOCK_H */
