/* Clock calibration with a guaranteed interval (V3.3 stage F1).
 *
 * A source stamps captures with its own counter raw. The monitor knows, for each accepted sample, the
 * raw stamp and its own arrival time, and a DECLARED bound on the one-way latency of the path,
 *     arrival - capture in [lat_min_ns, lat_max_ns],
 * and on the drift of the source clock against its nominal rate, |rate / nominal - 1| <= max_drift_ppm.
 * The model is linear: capture = (1 + e) * x + b, where x is raw converted at the nominal rate
 * (relative to the first sample) and e, b are unknown. Every sample cuts the feasible set of (e, b)
 * with two half-planes; the set is a convex polygon kept by clipping. The mapped time of any raw
 * stamp is then an interval [lo, hi] (min and max of (1 + e) x + b over the polygon): if the
 * declared bounds and the linear model hold, the true capture time is inside it. The polygon is
 * kept within CG_CALIB_MAX_VERTICES by outward simplification only, so the interval never shrinks
 * below the truth.
 *
 * Status (cg_calib_status):
 *   UNCALIBRATED  fewer than two samples, or the half-width at the latest sample exceeds target;
 *   TRACKING      a recent sample and half-width <= target;
 *   HOLDOVER      no sample for longer than holdover_ns: the interval widens with the drift bound;
 *   INVALID       the samples contradict the declared bounds or the model (empty polygon: clock
 *                 step, wrong latency bound), or the holdover exceeded max_holdover_ns. Sticky
 *                 until cg_calib_reset.
 * Portable, no allocation; long double arithmetic with a 1 ns outward slack per constraint. */
#ifndef CG_CALIB_H
#define CG_CALIB_H

#include <stdint.h>

#ifndef CG_CALIB_MAX_VERTICES
#define CG_CALIB_MAX_VERTICES 24   /* a test build lowers it to exercise the outward simplification */
#endif

typedef enum {
    CG_CAL_UNCALIBRATED = 0,
    CG_CAL_TRACKING,
    CG_CAL_HOLDOVER,
    CG_CAL_INVALID
} cg_calib_status_t;

typedef struct {
    uint64_t nominal_num, nominal_den;   /* nominal ns per raw tick = num / den, both > 0 */
    uint64_t lat_min_ns, lat_max_ns;     /* declared one-way latency bounds, min <= max */
    uint32_t max_drift_ppm;              /* declared drift bound, > 0 */
    uint64_t target_ns;                  /* TRACKING when the half-width is at most this */
    uint64_t holdover_ns;                /* no sample for longer: HOLDOVER */
    uint64_t max_holdover_ns;            /* no sample for longer: INVALID */
} cg_calib_params_t;

typedef struct {
    long double e, b;
} cg_calib_point_t;

typedef struct {
    cg_calib_params_t p;
    cg_calib_point_t v[CG_CALIB_MAX_VERTICES * 2 + 4];
    uint32_t n;                          /* vertices of the feasible polygon */
    uint64_t samples;
    uint64_t raw0, arr0;                 /* origin: first sample */
    long double x0_scale;                /* nominal ns per tick as a long double */
    uint64_t last_raw, last_arrival;
    uint64_t simplifications;            /* outward simplifications done (interval may be wider) */
    int invalid;
} cg_calib_t;

/* Returns 0, or -1 for inconsistent parameters. */
int cg_calib_init(cg_calib_t *c, const cg_calib_params_t *p);
void cg_calib_reset(cg_calib_t *c);
/* Adds one accepted sample. Returns the status after it. Raw stamps must not go backwards. */
cg_calib_status_t cg_calib_add(cg_calib_t *c, uint64_t raw, uint64_t arrival_ns);
/* Interval of the capture time of raw (ns on the monitor's clock). Returns -1 if not available
 * (fewer than one sample or INVALID). */
int cg_calib_map(const cg_calib_t *c, uint64_t raw, uint64_t *lo_ns, uint64_t *hi_ns);
cg_calib_status_t cg_calib_status(const cg_calib_t *c, uint64_t now_ns);
const char *cg_calib_status_name(cg_calib_status_t s);

#endif /* CG_CALIB_H */
