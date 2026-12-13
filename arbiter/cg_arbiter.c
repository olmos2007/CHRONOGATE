/* cg_arbiter.c - integer command arbiter; see include/cg_arbiter.h for the rules.
 * Portable C11, no QNX API, no floating point in the decision path, no allocation. */
#include "cg_arbiter.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t clamp64(int64_t v, int64_t lo, int64_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }
static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }

static uint32_t sat_inc(uint32_t x)
{
    return x == UINT32_MAX ? x : x + 1u;
}

/* then <= now and now - then <= max_age, without signed overflow */
static int age_within(int64_t now, int64_t then, int64_t max_age)
{
    if (then > now || max_age < 0) return 0;
    return (uint64_t)now - (uint64_t)then <= (uint64_t)max_age;
}

/* serial-number order: a is after b if 0 < a - b < 2^31 (mod 2^32) */
static int seq_after(uint32_t a, uint32_t b)
{
    const uint32_t d = a - b;
    return d != 0u && d < UINT32_C(0x80000000);
}

static int lane_trusted(const cg_arb_config_t *c, const cg_arb_lane_t *l, int64_t t)
{
    if (l->verdict != CG_ARB_VERDICT_PASS || l->state_valid == 0) return 0;
    if (!age_within(t, l->verdict_t_ns, c->verdict_max_age_ns)) return 0;
    if (l->alpha_mdeg < -CG_ARB_ALPHA_LIMIT_MDEG || l->alpha_mdeg > CG_ARB_ALPHA_LIMIT_MDEG) return 0;
    if (l->bank_mdeg < -CG_ARB_BANK_LIMIT_MDEG || l->bank_mdeg > CG_ARB_BANK_LIMIT_MDEG) return 0;
    if (l->ias_cmps < 0 || l->ias_cmps > CG_ARB_IAS_LIMIT_CMPS) return 0;
    return 1;
}

static int cmd_plausible(const cg_arb_input_t *in)
{
    return in->cmd_valid != 0 &&
           in->cmd_nz_mg >= -CG_ARB_CMD_NZ_LIMIT_MG && in->cmd_nz_mg <= CG_ARB_CMD_NZ_LIMIT_MG &&
           in->cmd_p_mdps >= -CG_ARB_CMD_P_LIMIT_MDPS && in->cmd_p_mdps <= CG_ARB_CMD_P_LIMIT_MDPS &&
           in->cmd_thr_pm >= -CG_ARB_CMD_THR_LIMIT_PM && in->cmd_thr_pm <= CG_ARB_CMD_THR_LIMIT_PM;
}

void cg_arb_config_defaults(cg_arb_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->nz_min_mg = -1000;
    c->nz_max_mg = 2500;
    c->p_max_mdps = 30000;
    c->alt_nz_max_mg = 2000;
    c->alt_p_max_mdps = 15000;
    c->thr_min_pm = 0;
    c->thr_max_pm = 1000;
    c->nz_slew_mg = 100;
    c->p_slew_mdps = 2000;
    c->alpha_soft_mdeg = 9000;
    c->alpha_prot_mdeg = 12000;
    c->nz_alpha_cap_mg = 1000;
    c->ias_min_cmps = 4500;
    c->thr_floor_pm = 600;
    c->bank_max_mdeg = 60000;
    c->nz_high_mg = 2000;
    c->high_max_frames = 50u;
    c->high_recover_frames = 50u;
    c->verdict_max_age_ns = INT64_C(60000000);
    c->cmd_max_age_ns = INT64_C(60000000);
    c->reengage_frames = 10u;
    c->lane_return_frames = 25u;
    c->fb_nz_mg = 1000;
    c->fb_p_mdps = 0;
    c->fb_thr_pm = 500;
}

static int fail(char *err, size_t errlen, const char *fmt, ...)
{
    if (err != NULL && errlen > 0u) {
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

int cg_arb_config_validate(const cg_arb_config_t *c, char *err, size_t errlen)
{
    if (c->nz_min_mg < -CG_ARB_CMD_NZ_LIMIT_MG || c->nz_max_mg > CG_ARB_CMD_NZ_LIMIT_MG)
        return fail(err, errlen, "nz box outside +/-%d mg", CG_ARB_CMD_NZ_LIMIT_MG);
    if (!(c->nz_min_mg <= c->fb_nz_mg && c->fb_nz_mg <= c->alt_nz_max_mg && c->alt_nz_max_mg <= c->nz_max_mg))
        return fail(err, errlen, "need nz_min <= fb_nz <= alt_nz_max <= nz_max");
    if (!(c->nz_min_mg <= c->nz_alpha_cap_mg && c->nz_alpha_cap_mg <= c->alt_nz_max_mg))
        return fail(err, errlen, "need nz_min <= nz_alpha_cap <= alt_nz_max");
    if (!(c->nz_min_mg <= c->nz_high_mg && c->nz_high_mg <= c->nz_max_mg))
        return fail(err, errlen, "need nz_min <= nz_high <= nz_max");
    if (c->fb_nz_mg > c->nz_alpha_cap_mg || c->fb_nz_mg > c->nz_high_mg)
        return fail(err, errlen, "fallback nz must not exceed nz_alpha_cap or nz_high");
    if (!(0 <= c->alt_p_max_mdps && c->alt_p_max_mdps <= c->p_max_mdps && c->p_max_mdps <= CG_ARB_CMD_P_LIMIT_MDPS))
        return fail(err, errlen, "need 0 <= alt_p_max <= p_max <= %d", CG_ARB_CMD_P_LIMIT_MDPS);
    if (c->fb_p_mdps < -c->alt_p_max_mdps || c->fb_p_mdps > c->alt_p_max_mdps)
        return fail(err, errlen, "fallback roll rate outside the reduced box");
    if (!(0 <= c->thr_min_pm && c->thr_min_pm <= c->thr_floor_pm && c->thr_floor_pm <= c->thr_max_pm &&
          c->thr_max_pm <= 1000))
        return fail(err, errlen, "need 0 <= thr_min <= thr_floor <= thr_max <= 1000");
    if (c->fb_thr_pm < c->thr_min_pm || c->fb_thr_pm > c->thr_max_pm)
        return fail(err, errlen, "fallback throttle outside [thr_min, thr_max]");
    if (c->nz_slew_mg <= 0 || c->p_slew_mdps <= 0 || c->nz_slew_mg > CG_ARB_CMD_NZ_LIMIT_MG ||
        c->p_slew_mdps > CG_ARB_CMD_P_LIMIT_MDPS)
        return fail(err, errlen, "slew limits must be positive and within the command limits");
    if (!(-CG_ARB_ALPHA_LIMIT_MDEG <= c->alpha_soft_mdeg && c->alpha_soft_mdeg < c->alpha_prot_mdeg &&
          c->alpha_prot_mdeg <= CG_ARB_ALPHA_LIMIT_MDEG))
        return fail(err, errlen, "need alpha_soft < alpha_prot within +/-%d mdeg", CG_ARB_ALPHA_LIMIT_MDEG);
    if (c->ias_min_cmps < 0 || c->ias_min_cmps > CG_ARB_IAS_LIMIT_CMPS)
        return fail(err, errlen, "ias_min outside [0, %d] cm/s", CG_ARB_IAS_LIMIT_CMPS);
    if (c->bank_max_mdeg <= 0 || c->bank_max_mdeg > CG_ARB_BANK_LIMIT_MDEG)
        return fail(err, errlen, "bank_max outside (0, %d] mdeg", CG_ARB_BANK_LIMIT_MDEG);
    if (c->high_max_frames < 1u || c->high_recover_frames < 1u)
        return fail(err, errlen, "high_max_frames and high_recover_frames must be >= 1");
    if (c->verdict_max_age_ns < 0 || c->cmd_max_age_ns < 0 || c->verdict_max_age_ns > INT64_C(10000000000) ||
        c->cmd_max_age_ns > INT64_C(10000000000))
        return fail(err, errlen, "ages must lie in [0, 10 s]");
    return 0;
}

void cg_arb_init(cg_arb_state_t *s, const cg_arb_config_t *c)
{
    memset(s, 0, sizeof(*s));
    s->mode = CG_ARB_MODE_FALLBACK;
    s->lane = -1;
    s->prev_nz_mg = c->fb_nz_mg;
    s->prev_p_mdps = c->fb_p_mdps;
    s->prev_thr_pm = c->fb_thr_pm;
}

void cg_arb_step(const cg_arb_config_t *c, cg_arb_state_t *s, const cg_arb_input_t *in, cg_arb_output_t *out)
{
    uint32_t reasons = 0u;
    const int clock_ok = !(s->have_t && in->t_ns <= s->last_t_ns);
    int trusted[CG_ARB_LANES];
    for (int i = 0; i < CG_ARB_LANES; ++i) trusted[i] = clock_ok && lane_trusted(c, &in->lane[i], in->t_ns);
    if (!clock_ok) reasons |= CG_ARB_R_CLOCK;

    /* reconfiguration: keep a trusted active lane; leave lane 1 for lane 0 only after a dwell;
       an untrusted active lane is replaced in the same frame by the first trusted lane */
    const uint32_t a_count = trusted[0] ? sat_inc(s->a_trusted_count) : 0u;
    int32_t lane;
    if (s->lane >= 0 && s->lane < CG_ARB_LANES && trusted[s->lane]) {
        lane = s->lane;
        if (lane == 1 && trusted[0] && a_count >= c->lane_return_frames) lane = 0;
    } else {
        lane = trusted[0] ? 0 : (trusted[1] ? 1 : -1);
    }
    if (lane != s->lane) reasons |= CG_ARB_R_LANE_SWITCH;

    /* command checks */
    uint32_t cmd_bad = 0u;
    if (!cmd_plausible(in)) cmd_bad |= CG_ARB_R_CMD_INVALID;
    if (!age_within(in->t_ns, in->cmd_t_ns, c->cmd_max_age_ns)) cmd_bad |= CG_ARB_R_CMD_STALE;
    const int replay = s->have_seq && !seq_after(in->cmd_seq, s->last_seq);
    if (replay) cmd_bad |= CG_ARB_R_CMD_REPLAY;

    /* authority */
    const int clean = lane >= 0 && cmd_bad == 0u;
    const uint32_t clean_count = clean ? sat_inc(s->clean_count) : 0u;
    int32_t mode;
    if (lane < 0) {
        mode = CG_ARB_MODE_FALLBACK;
        reasons |= CG_ARB_R_NO_STATE | cmd_bad;
    } else if (cmd_bad != 0u) {
        mode = CG_ARB_MODE_FALLBACK;
        reasons |= cmd_bad;
    } else if (s->mode == CG_ARB_MODE_FALLBACK && clean_count < c->reengage_frames) {
        mode = CG_ARB_MODE_FALLBACK;
        reasons |= CG_ARB_R_DWELL;
    } else {
        mode = lane == 0 ? CG_ARB_MODE_NORMAL : CG_ARB_MODE_ALTERNATE;
    }

    /* target, then the rate limit from the previous output */
    int64_t tn, tp, tt;
    if (mode == CG_ARB_MODE_FALLBACK) {
        tn = c->fb_nz_mg;
        tp = c->fb_p_mdps;
        tt = c->fb_thr_pm;
    } else {
        tn = in->cmd_nz_mg;
        tp = in->cmd_p_mdps;
        tt = in->cmd_thr_pm;
    }
    const int64_t sn = (int64_t)s->prev_nz_mg + clamp64(tn - s->prev_nz_mg, -(int64_t)c->nz_slew_mg, c->nz_slew_mg);
    const int64_t sp = (int64_t)s->prev_p_mdps + clamp64(tp - s->prev_p_mdps, -(int64_t)c->p_slew_mdps, c->p_slew_mdps);
    const int64_t st = tt;
    if (sn != tn || sp != tp) reasons |= CG_ARB_R_SLEW;

    /* hard limits: box of the mode, protections (only with trusted state), exposure */
    const int reduced = mode != CG_ARB_MODE_NORMAL;
    const int64_t box_hi = reduced ? c->alt_nz_max_mg : c->nz_max_mg;
    const int64_t box_p = reduced ? c->alt_p_max_mdps : c->p_max_mdps;
    int64_t nz_lo = c->nz_min_mg, nz_hi = box_hi;
    int64_t p_lo = -box_p, p_hi = box_p;
    int64_t t_lo = c->thr_min_pm, t_hi = c->thr_max_pm;
    uint32_t lim = 0u;
    /* a rule's bit is set when the target or the rate-limited value violates the rule's bound */
    if (min64(sn, tn) < nz_lo || max64(sn, tn) > box_hi || min64(sp, tp) < -box_p || max64(sp, tp) > box_p ||
        st < t_lo || st > t_hi)
        lim |= CG_ARB_R_BOX;
    if (lane >= 0) {
        const cg_arb_lane_t *l = &in->lane[lane];
        const int64_t a = l->alpha_mdeg;
        int64_t cap = box_hi;
        if (a >= c->alpha_prot_mdeg) {
            cap = c->nz_alpha_cap_mg;
        } else if (a > c->alpha_soft_mdeg) {
            /* both factors are non-negative: truncation equals floor in C, Python and the SMT model */
            cap = c->nz_alpha_cap_mg + (box_hi - c->nz_alpha_cap_mg) * (c->alpha_prot_mdeg - a) /
                                           ((int64_t)c->alpha_prot_mdeg - c->alpha_soft_mdeg);
        }
        nz_hi = min64(nz_hi, cap);
        if (max64(sn, tn) > cap) lim |= CG_ARB_R_ALPHA;
        if (l->ias_cmps < c->ias_min_cmps) {
            nz_hi = min64(nz_hi, c->nz_alpha_cap_mg);
            t_lo = max64(t_lo, c->thr_floor_pm);
            if (max64(sn, tn) > c->nz_alpha_cap_mg || st < c->thr_floor_pm) lim |= CG_ARB_R_SPEED;
        }
        if (l->bank_mdeg >= c->bank_max_mdeg) {
            p_hi = min64(p_hi, 0);
            if (max64(sp, tp) > 0) lim |= CG_ARB_R_BANK;
        }
        if (l->bank_mdeg <= -c->bank_max_mdeg) {
            p_lo = max64(p_lo, 0);
            if (min64(sp, tp) < 0) lim |= CG_ARB_R_BANK;
        }
    }
    const int exposure = s->recover_count > 0u || s->high_count >= c->high_max_frames;
    if (exposure) {
        nz_hi = min64(nz_hi, c->nz_high_mg);
        if (max64(sn, tn) > c->nz_high_mg) lim |= CG_ARB_R_EXPOSURE;
    }
    const int64_t on = clamp64(sn, nz_lo, nz_hi);
    const int64_t op = clamp64(sp, p_lo, p_hi);
    const int64_t ot = clamp64(st, t_lo, t_hi);
    reasons |= lim;

    int32_t decision;
    if (mode == CG_ARB_MODE_FALLBACK) decision = CG_ARB_FALLBACK;
    else if (on == in->cmd_nz_mg && op == in->cmd_p_mdps && ot == in->cmd_thr_pm) decision = CG_ARB_ACCEPT;
    else decision = CG_ARB_CLAMP;

    out->decision = decision;
    out->mode = mode;
    out->lane = lane;
    out->reasons = reasons;
    out->nz_mg = (int32_t)on;
    out->p_mdps = (int32_t)op;
    out->thr_pm = (int32_t)ot;

    /* state update */
    s->high_count = on > c->nz_high_mg ? sat_inc(s->high_count) : 0u;
    if (exposure) s->recover_count = s->recover_count > 0u ? s->recover_count - 1u : c->high_recover_frames - 1u;
    else s->recover_count = 0u;
    if (!replay) {
        s->have_seq = 1;
        s->last_seq = in->cmd_seq;
    }
    if (clock_ok) {
        s->have_t = 1;
        s->last_t_ns = in->t_ns;
    }
    s->mode = mode;
    s->lane = lane;
    s->prev_nz_mg = out->nz_mg;
    s->prev_p_mdps = out->p_mdps;
    s->prev_thr_pm = out->thr_pm;
    s->clean_count = clean_count;
    s->a_trusted_count = a_count;
    s->frames++;
}

int cg_arb_from_double(double x, double scale, int32_t limit, int32_t *out)
{
    if (!(x == x) || !(scale == scale) || limit < 0) return -1; /* NaN */
    if (x > 1e300 || x < -1e300) return -1;                     /* infinite or absurd */
    const double y = x * scale;
    if (!(y >= -(double)limit && y <= (double)limit)) return -1;
    const int64_t r = y >= 0.0 ? (int64_t)(y + 0.5) : -(int64_t)(-y + 0.5);
    if (r < -(int64_t)limit || r > (int64_t)limit) return -1;
    *out = (int32_t)r;
    return 0;
}

const char *cg_arb_decision_name(int32_t d)
{
    switch (d) {
    case CG_ARB_ACCEPT: return "ACCEPT";
    case CG_ARB_CLAMP: return "CLAMP";
    case CG_ARB_FALLBACK: return "FALLBACK";
    default: return "UNKNOWN";
    }
}

const char *cg_arb_mode_name(int32_t m)
{
    switch (m) {
    case CG_ARB_MODE_NORMAL: return "NORMAL";
    case CG_ARB_MODE_ALTERNATE: return "ALTERNATE";
    case CG_ARB_MODE_FALLBACK: return "FALLBACK";
    default: return "UNKNOWN";
    }
}

const char *cg_arb_verdict_name(int32_t v)
{
    switch (v) {
    case CG_ARB_VERDICT_NONE: return "NONE";
    case CG_ARB_VERDICT_PASS: return "PASS";
    case CG_ARB_VERDICT_FAIL: return "FAIL";
    case CG_ARB_VERDICT_INDETERMINATE: return "INDETERMINATE";
    default: return "UNKNOWN";
    }
}

int cg_arb_verdict_parse(const char *text)
{
    for (int v = CG_ARB_VERDICT_NONE; v <= CG_ARB_VERDICT_INDETERMINATE; ++v)
        if (strcmp(text, cg_arb_verdict_name(v)) == 0) return v;
    return -1;
}

static const struct {
    uint32_t bit;
    const char *name;
} k_reason_names[] = {
    {CG_ARB_R_BOX, "BOX"}, {CG_ARB_R_ALPHA, "ALPHA"}, {CG_ARB_R_SPEED, "SPEED"}, {CG_ARB_R_BANK, "BANK"},
    {CG_ARB_R_EXPOSURE, "EXPOSURE"}, {CG_ARB_R_SLEW, "SLEW"}, {CG_ARB_R_NO_STATE, "NO_STATE"},
    {CG_ARB_R_CMD_INVALID, "CMD_INVALID"}, {CG_ARB_R_CMD_STALE, "CMD_STALE"}, {CG_ARB_R_CMD_REPLAY, "CMD_REPLAY"},
    {CG_ARB_R_DWELL, "DWELL"}, {CG_ARB_R_CLOCK, "CLOCK"}, {CG_ARB_R_LANE_SWITCH, "LANE_SWITCH"},
};

const char *cg_arb_reasons_text(uint32_t reasons, char *buf, size_t n)
{
    size_t used = 0u;
    if (n == 0u) return buf;
    buf[0] = '\0';
    for (size_t i = 0; i < sizeof(k_reason_names) / sizeof(k_reason_names[0]); ++i) {
        if ((reasons & k_reason_names[i].bit) == 0u) continue;
        const int w = snprintf(buf + used, n - used, "%s%s", used ? "|" : "", k_reason_names[i].name);
        if (w < 0 || (size_t)w >= n - used) break;
        used += (size_t)w;
    }
    if (used == 0u) (void)snprintf(buf, n, "-");
    return buf;
}

/* ---- configuration file ---- */

typedef enum { K_I32, K_U32, K_MS } key_kind_t;

static const struct {
    const char *key;
    size_t offset;
    key_kind_t kind;
} k_keys[] = {
    {"nz_min_mg", offsetof(cg_arb_config_t, nz_min_mg), K_I32},
    {"nz_max_mg", offsetof(cg_arb_config_t, nz_max_mg), K_I32},
    {"p_max_mdps", offsetof(cg_arb_config_t, p_max_mdps), K_I32},
    {"alt_nz_max_mg", offsetof(cg_arb_config_t, alt_nz_max_mg), K_I32},
    {"alt_p_max_mdps", offsetof(cg_arb_config_t, alt_p_max_mdps), K_I32},
    {"thr_min_pm", offsetof(cg_arb_config_t, thr_min_pm), K_I32},
    {"thr_max_pm", offsetof(cg_arb_config_t, thr_max_pm), K_I32},
    {"nz_slew_mg", offsetof(cg_arb_config_t, nz_slew_mg), K_I32},
    {"p_slew_mdps", offsetof(cg_arb_config_t, p_slew_mdps), K_I32},
    {"alpha_soft_mdeg", offsetof(cg_arb_config_t, alpha_soft_mdeg), K_I32},
    {"alpha_prot_mdeg", offsetof(cg_arb_config_t, alpha_prot_mdeg), K_I32},
    {"nz_alpha_cap_mg", offsetof(cg_arb_config_t, nz_alpha_cap_mg), K_I32},
    {"ias_min_cmps", offsetof(cg_arb_config_t, ias_min_cmps), K_I32},
    {"thr_floor_pm", offsetof(cg_arb_config_t, thr_floor_pm), K_I32},
    {"bank_max_mdeg", offsetof(cg_arb_config_t, bank_max_mdeg), K_I32},
    {"nz_high_mg", offsetof(cg_arb_config_t, nz_high_mg), K_I32},
    {"high_max_frames", offsetof(cg_arb_config_t, high_max_frames), K_U32},
    {"high_recover_frames", offsetof(cg_arb_config_t, high_recover_frames), K_U32},
    {"verdict_max_age_ms", offsetof(cg_arb_config_t, verdict_max_age_ns), K_MS},
    {"cmd_max_age_ms", offsetof(cg_arb_config_t, cmd_max_age_ns), K_MS},
    {"reengage_frames", offsetof(cg_arb_config_t, reengage_frames), K_U32},
    {"lane_return_frames", offsetof(cg_arb_config_t, lane_return_frames), K_U32},
    {"fb_nz_mg", offsetof(cg_arb_config_t, fb_nz_mg), K_I32},
    {"fb_p_mdps", offsetof(cg_arb_config_t, fb_p_mdps), K_I32},
    {"fb_thr_pm", offsetof(cg_arb_config_t, fb_thr_pm), K_I32},
};

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') ++s;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
    *e = '\0';
    return s;
}

static int set_key(cg_arb_config_t *c, const char *key, const char *value, unsigned line, char *err, size_t errlen)
{
    char *end = NULL;
    long long v;
    errno = 0;
    v = strtoll(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0')
        return fail(err, errlen, "line %u: %s: not an integer: '%s'", line, key, value);
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); ++i) {
        if (strcmp(k_keys[i].key, key) != 0) continue;
        unsigned char *base = (unsigned char *)c + k_keys[i].offset;
        switch (k_keys[i].kind) {
        case K_I32: {
            if (v < INT32_MIN || v > INT32_MAX) return fail(err, errlen, "line %u: %s out of range", line, key);
            const int32_t x = (int32_t)v;
            memcpy(base, &x, sizeof(x));
            return 0;
        }
        case K_U32: {
            if (v < 0 || v > (long long)UINT32_MAX) return fail(err, errlen, "line %u: %s out of range", line, key);
            const uint32_t x = (uint32_t)v;
            memcpy(base, &x, sizeof(x));
            return 0;
        }
        case K_MS: {
            if (v < 0 || v > 10000) return fail(err, errlen, "line %u: %s outside [0, 10000] ms", line, key);
            const int64_t x = (int64_t)v * INT64_C(1000000);
            memcpy(base, &x, sizeof(x));
            return 0;
        }
        default:
            break;
        }
    }
    return fail(err, errlen, "line %u: unknown key '%s'", line, key);
}

int cg_arb_config_parse_string(const char *text, cg_arb_config_t *c, char *err, size_t errlen)
{
    char line[256];
    unsigned lineno = 0u;
    int in_section = 0, seen_section = 0;
    const char *p = text;
    cg_arb_config_defaults(c);
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        const size_t len = nl ? (size_t)(nl - p) : strlen(p);
        ++lineno;
        if (len >= sizeof(line)) return fail(err, errlen, "line %u: too long", lineno);
        memcpy(line, p, len);
        line[len] = '\0';
        p += len + (nl ? 1u : 0u);
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *s = trim(line);
        if (*s == '\0') continue;
        if (*s == '[') {
            if (strcmp(s, "[arbiter]") != 0) return fail(err, errlen, "line %u: unknown section %s", lineno, s);
            if (seen_section) return fail(err, errlen, "line %u: [arbiter] given twice", lineno);
            in_section = seen_section = 1;
            continue;
        }
        if (!in_section) return fail(err, errlen, "line %u: key outside [arbiter]", lineno);
        char *eq = strchr(s, '=');
        if (eq == NULL) return fail(err, errlen, "line %u: expected key = value", lineno);
        *eq = '\0';
        if (set_key(c, trim(s), trim(eq + 1), lineno, err, errlen) != 0) return -1;
    }
    if (!seen_section) return fail(err, errlen, "no [arbiter] section");
    return cg_arb_config_validate(c, err, errlen);
}

int cg_arb_config_load(const char *path, cg_arb_config_t *c, char *err, size_t errlen)
{
    char buf[16384];
    FILE *f = fopen(path, "rb");
    if (f == NULL) return fail(err, errlen, "%s: %s", path, strerror(errno));
    const size_t n = fread(buf, 1, sizeof(buf) - 1u, f);
    const int bad = ferror(f) || !feof(f);
    fclose(f);
    if (bad) return fail(err, errlen, "%s: read error or larger than %zu bytes", path, sizeof(buf) - 1u);
    buf[n] = '\0';
    if (memchr(buf, '\0', n) != NULL) return fail(err, errlen, "%s: NUL byte", path);
    return cg_arb_config_parse_string(buf, c, err, errlen);
}
