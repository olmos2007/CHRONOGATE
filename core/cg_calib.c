#include "cg_calib.h"

#include <string.h>

#define SLACK 1.0L   /* ns of outward slack per constraint against rounding */

int cg_calib_init(cg_calib_t *c, const cg_calib_params_t *p)
{
    if (p->nominal_num == 0u || p->nominal_den == 0u || p->lat_min_ns > p->lat_max_ns || p->max_drift_ppm == 0u ||
        p->max_drift_ppm >= 1000000u || p->holdover_ns > p->max_holdover_ns)
        return -1;
    memset(c, 0, sizeof(*c));
    c->p = *p;
    c->x0_scale = (long double)p->nominal_num / (long double)p->nominal_den;
    cg_calib_reset(c);
    return 0;
}

void cg_calib_reset(cg_calib_t *c)
{
    const cg_calib_params_t p = c->p;
    const long double x0 = c->x0_scale;
    memset(c, 0, sizeof(*c));
    c->p = p;
    c->x0_scale = x0;
}

/* Keep the side a*e + bcoef*b <= rhs. */
static void clip(cg_calib_t *c, long double a, long double bcoef, long double rhs)
{
    cg_calib_point_t out[CG_CALIB_MAX_VERTICES * 2 + 4];
    uint32_t m = 0;
    for (uint32_t i = 0; i < c->n; ++i) {
        const cg_calib_point_t P = c->v[i], Q = c->v[(i + 1u) % c->n];
        const long double fp = a * P.e + bcoef * P.b - rhs, fq = a * Q.e + bcoef * Q.b - rhs;
        if (fp <= 0.0L) out[m++] = P;
        if ((fp < 0.0L && fq > 0.0L) || (fp > 0.0L && fq < 0.0L)) {
            const long double t = fp / (fp - fq);
            out[m].e = P.e + t * (Q.e - P.e);
            out[m].b = P.b + t * (Q.b - P.b);
            m++;
        }
        if (m >= CG_CALIB_MAX_VERTICES * 2 + 2) break;   /* cannot happen for a convex polygon */
    }
    memcpy(c->v, out, m * sizeof(out[0]));
    c->n = m;
}

static long double cross(cg_calib_point_t o, cg_calib_point_t a, cg_calib_point_t b)
{
    return (a.e - o.e) * (b.b - o.b) - (a.b - o.b) * (b.e - o.e);
}

/* Outward simplification: replace the edge (B, C) = (v[k], v[k+1]) by the intersection X of the
 * neighbouring edges (A, B) and (D, C) extended beyond B and C; the polygon only grows (by the
 * triangle B X C). Picks the replacement that adds the least area. */
static void simplify(cg_calib_t *c)
{
    while (c->n > CG_CALIB_MAX_VERTICES) {
        long double best_area = -1.0L;
        uint32_t best = 0;
        cg_calib_point_t best_pt = { 0.0L, 0.0L };
        for (uint32_t k = 0; k < c->n; ++k) {
            /* replace vertices k and k+1 by the intersection of edges (k-1,k) and (k+1,k+2) */
            const cg_calib_point_t A = c->v[(k + c->n - 1u) % c->n], B = c->v[k];
            const cg_calib_point_t C = c->v[(k + 1u) % c->n], D = c->v[(k + 2u) % c->n];
            const long double d1e = B.e - A.e, d1b = B.b - A.b, d2e = C.e - D.e, d2b = C.b - D.b;
            const long double den = d1e * d2b - d1b * d2e;
            long double t, s, area;
            cg_calib_point_t X;
            if (den == 0.0L) continue;
            t = ((D.e - A.e) * d2b - (D.b - A.b) * d2e) / den;
            s = ((D.e - A.e) * d1b - (D.b - A.b) * d1e) / den;
            if (t < 1.0L || s < 1.0L) continue;         /* the edges diverge: no outward point */
            X.e = A.e + t * d1e;
            X.b = A.b + t * d1b;
            area = cross(B, X, C);
            if (area < 0.0L) area = -area;
            if (best_area < 0.0L || area < best_area) { best_area = area; best = k; best_pt = X; }
        }
        if (best_area < 0.0L) return;                   /* nothing safe to remove */
        c->v[best] = best_pt;
        for (uint32_t j = (best + 1u) % c->n; j + 1u < c->n; ++j) c->v[j] = c->v[j + 1u];
        c->n--;
        c->simplifications++;
    }
}

cg_calib_status_t cg_calib_add(cg_calib_t *c, uint64_t raw, uint64_t arrival_ns)
{
    long double x, y;
    if (c->invalid) return CG_CAL_INVALID;
    if (c->samples == 0u) {
        const long double ppm = (long double)c->p.max_drift_ppm / 1e6L;
        const long double big = 1e15L;
        c->raw0 = raw;
        c->arr0 = arrival_ns;
        c->n = 4;
        c->v[0].e = -ppm; c->v[0].b = -big;
        c->v[1].e = ppm;  c->v[1].b = -big;
        c->v[2].e = ppm;  c->v[2].b = big;
        c->v[3].e = -ppm; c->v[3].b = big;
    } else if (raw < c->last_raw) {
        c->invalid = 1;                                 /* a counter that goes back is not this model */
        return CG_CAL_INVALID;
    }
    x = (long double)(raw - c->raw0) * c->x0_scale;
    y = (long double)arrival_ns - (long double)c->arr0;
    /* capture = (1 + e) x + b  in [y - lat_max, y - lat_min]  (relative to the first arrival) */
    clip(c, x, 1.0L, y - (long double)c->p.lat_min_ns - x + SLACK);
    if (c->n > 0u) clip(c, -x, -1.0L, -(y - (long double)c->p.lat_max_ns - x) + SLACK);
    c->samples++;
    c->last_raw = raw;
    c->last_arrival = arrival_ns;
    if (c->n < 3u) {
        c->invalid = 1;
        return CG_CAL_INVALID;
    }
    simplify(c);
    return cg_calib_status(c, arrival_ns);
}

int cg_calib_map(const cg_calib_t *c, uint64_t raw, uint64_t *lo_ns, uint64_t *hi_ns)
{
    long double x, lo = 0.0L, hi = 0.0L;
    if (c->invalid || c->samples == 0u) return -1;
    x = ((long double)raw - (long double)c->raw0) * c->x0_scale;
    for (uint32_t i = 0; i < c->n; ++i) {
        const long double t = (1.0L + c->v[i].e) * x + c->v[i].b;
        if (i == 0u || t < lo) lo = t;
        if (i == 0u || t > hi) hi = t;
    }
    lo += (long double)c->arr0 - SLACK;
    hi += (long double)c->arr0 + SLACK;
    if (lo < 0.0L || hi > 1.8e19L) return -1;
    *lo_ns = (uint64_t)lo;                              /* floor */
    *hi_ns = (uint64_t)hi + ((long double)(uint64_t)hi < hi ? 1u : 0u);   /* ceil */
    return 0;
}

cg_calib_status_t cg_calib_status(const cg_calib_t *c, uint64_t now_ns)
{
    uint64_t lo, hi, idle;
    if (c->invalid) return CG_CAL_INVALID;
    if (c->samples < 2u || cg_calib_map(c, c->last_raw, &lo, &hi) != 0) return CG_CAL_UNCALIBRATED;
    idle = now_ns > c->last_arrival ? now_ns - c->last_arrival : 0u;
    if (idle > c->p.max_holdover_ns) return CG_CAL_INVALID;
    if ((hi - lo) / 2u > c->p.target_ns) return CG_CAL_UNCALIBRATED;
    return idle > c->p.holdover_ns ? CG_CAL_HOLDOVER : CG_CAL_TRACKING;
}

const char *cg_calib_status_name(cg_calib_status_t s)
{
    switch (s) {
    case CG_CAL_UNCALIBRATED: return "UNCALIBRATED";
    case CG_CAL_TRACKING: return "TRACKING";
    case CG_CAL_HOLDOVER: return "HOLDOVER";
    case CG_CAL_INVALID: return "INVALID";
    }
    return "?";
}
