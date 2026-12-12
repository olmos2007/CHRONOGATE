/* Checked time arithmetic. Every function returns 0 on success and -1 when the result is not
 * representable; the output is untouched on failure. Used wherever an offset from a scenario,
 * a config value or a clock reading is combined with another time value (audit P0-01, P0-02). */
#ifndef CG_TIME_H
#define CG_TIME_H

#include <stdint.h>

/* Hard upper bound for any scenario horizon: 30 days in ns. Config may only lower it. */
#define CG_HORIZON_LIMIT_NS   (UINT64_C(30) * 24u * 3600u * UINT64_C(1000000000))
#define CG_HORIZON_DEFAULT_NS (UINT64_C(24) * 3600u * UINT64_C(1000000000))
/* Replay time scale: 0 means "as fast as possible", otherwise [MIN, MAX]. */
#define CG_SPEED_MIN 0.01
#define CG_SPEED_MAX 100.0

int cg_u64_add(uint64_t a, uint64_t b, uint64_t *out);
int cg_u64_sub(uint64_t a, uint64_t b, uint64_t *out);          /* fails if b > a */
int cg_u64_mul(uint64_t a, uint64_t b, uint64_t *out);
int cg_u64_add_signed(uint64_t base, int64_t offset, uint64_t *out); /* base + offset in [0, UINT64_MAX] */
int cg_u64_round_up(uint64_t t, uint64_t period, uint64_t *out); /* period > 0; smallest k*period >= t */
/* offset / speed for speed in [CG_SPEED_MIN, CG_SPEED_MAX]; speed == 0 returns offset unchanged. */
int cg_scale_offset(uint64_t offset_ns, double speed, uint64_t *out);
/* t0 + offset/speed for a signed offset (event time rebased on a monotonic epoch). */
int cg_rebase_signed(uint64_t t0, int64_t offset_ns, double speed, uint64_t *out);
int cg_speed_valid(double speed);

#endif /* CG_TIME_H */
