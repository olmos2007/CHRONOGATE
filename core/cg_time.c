#include "cg_time.h"

#include <stddef.h>

/* Largest double strictly below 2^64; converting anything >= 2^64 to uint64_t is undefined. */
#define CG_U64_DOUBLE_LIMIT 18446744073709549568.0

int cg_u64_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL || a > UINT64_MAX - b) return -1;
    *out = a + b;
    return 0;
}

int cg_u64_sub(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL || b > a) return -1;
    *out = a - b;
    return 0;
}

int cg_u64_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL) return -1;
    if (a != 0u && b > UINT64_MAX / a) return -1;
    *out = a * b;
    return 0;
}

int cg_u64_add_signed(uint64_t base, int64_t offset, uint64_t *out)
{
    if (out == NULL) return -1;
    if (offset >= 0) return cg_u64_add(base, (uint64_t)offset, out);
    /* -(offset + 1) + 1 is |offset| without negating INT64_MIN */
    return cg_u64_sub(base, (uint64_t)(-(offset + 1)) + 1u, out);
}

int cg_u64_round_up(uint64_t t, uint64_t period, uint64_t *out)
{
    uint64_t r;
    if (out == NULL || period == 0u) return -1;
    r = t % period;
    if (r == 0u) {
        *out = t;
        return 0;
    }
    return cg_u64_add(t, period - r, out);
}

int cg_speed_valid(double speed)
{
    return speed == 0.0 || (speed >= CG_SPEED_MIN && speed <= CG_SPEED_MAX);
}

int cg_scale_offset(uint64_t offset_ns, double speed, uint64_t *out)
{
    double q;
    if (out == NULL || !cg_speed_valid(speed)) return -1;
    if (speed == 0.0 || speed == 1.0) {
        *out = offset_ns;
        return 0;
    }
    q = (double)offset_ns / speed;
    if (!(q >= 0.0) || q >= CG_U64_DOUBLE_LIMIT) return -1;
    *out = (uint64_t)q;
    return 0;
}

int cg_rebase_signed(uint64_t t0, int64_t offset_ns, double speed, uint64_t *out)
{
    uint64_t mag;
    uint64_t scaled;
    if (out == NULL) return -1;
    mag = offset_ns >= 0 ? (uint64_t)offset_ns : (uint64_t)(-(offset_ns + 1)) + 1u;
    if (cg_scale_offset(mag, speed, &scaled) != 0) return -1;
    return offset_ns >= 0 ? cg_u64_add(t0, scaled, out) : cg_u64_sub(t0, scaled, out);
}
