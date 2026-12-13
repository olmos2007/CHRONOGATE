/* cg_arbiter.h - command arbiter for an untrusted (adaptive or learned) flight controller.
 *
 * NOT part of the monitor. CHRONOGATE's monitor only observes; this is a separate supervisor that
 * reads the monitor's window verdicts and decides, once per control frame, whether a command from an
 * untrusted controller may pass to the actuators, must be clamped to a declared flight envelope, or
 * must be replaced by a pre-declared fallback command. It is a research demonstrator: no flight
 * control law, no certification, no claim of airworthiness.
 *
 * Design rules (each one is a property checked by tests/tools/test_arbiter_formal.py):
 *   - Integer arithmetic only in the decision path (milli-g, millidegrees, cm/s, per mille, ns), so
 *     the C code, the Python reference and the SMT model compute the same numbers. Floating-point
 *     values from the controller are converted once, at the boundary, by cg_arb_from_double(); a
 *     non-finite or unrepresentable value makes the command invalid.
 *   - Unknown is never trusted: a lane's state is used only with a fresh PASS verdict (complete
 *     evidence, skew proven within its limit). FAIL, INDETERMINATE, a missing or stale verdict all
 *     mean "no state", and without state the controller has no authority.
 *   - The output is always inside the static box of the active mode, whatever the inputs.
 *   - Protections (angle of attack, low speed, bank) and the bounded high-load exposure rule are
 *     hard limits applied after the rate limit; a hard limit wins over the rate limit.
 *   - Authority is earned: the arbiter starts in FALLBACK and gives the controller authority only
 *     after reengage_frames consecutive clean frames; the same dwell applies after every fallback.
 *   - Reconfiguration is pre-declared: lane 0 (NORMAL) is preferred; when it loses its evidence the
 *     arbiter switches to lane 1 (ALTERNATE, reduced envelope) in the same frame; it returns to lane 0
 *     only after lane 0 has been trusted for lane_return_frames consecutive frames.
 */
#ifndef CG_ARBITER_H
#define CG_ARBITER_H

#include <stddef.h>
#include <stdint.h>

#define CG_ARB_LANES 2

/* plausibility ranges of a lane's state; values outside make the lane untrusted */
#define CG_ARB_ALPHA_LIMIT_MDEG 90000   /* |alpha| <= 90 deg */
#define CG_ARB_BANK_LIMIT_MDEG  180000  /* |bank|  <= 180 deg */
#define CG_ARB_IAS_LIMIT_CMPS   40000   /* 0 <= airspeed <= 400 m/s */
/* plausibility ranges of a command */
#define CG_ARB_CMD_NZ_LIMIT_MG   20000  /* |nz| <= 20 g */
#define CG_ARB_CMD_P_LIMIT_MDPS  720000 /* |p| <= 720 deg/s */
#define CG_ARB_CMD_THR_LIMIT_PM  2000   /* |throttle| <= 200 % */

typedef enum {
    CG_ARB_VERDICT_NONE = 0,          /* no window closed yet */
    CG_ARB_VERDICT_PASS = 1,
    CG_ARB_VERDICT_FAIL = 2,
    CG_ARB_VERDICT_INDETERMINATE = 3
} cg_arb_verdict_t;

typedef enum {
    CG_ARB_MODE_NORMAL = 0,     /* controller has authority, state from lane 0 */
    CG_ARB_MODE_ALTERNATE = 1,  /* controller has authority, state from lane 1, reduced envelope */
    CG_ARB_MODE_FALLBACK = 2    /* pre-declared fallback command, controller ignored */
} cg_arb_mode_t;

typedef enum {
    CG_ARB_ACCEPT = 0,          /* output == command */
    CG_ARB_CLAMP = 1,           /* controller has authority; at least one value was limited */
    CG_ARB_FALLBACK = 2         /* fallback command (itself rate-limited and boxed) */
} cg_arb_decision_t;

/* reason bits: limits that changed a value */
#define CG_ARB_R_BOX         (1u << 0)   /* static box of the mode */
#define CG_ARB_R_ALPHA       (1u << 1)   /* angle-of-attack protection */
#define CG_ARB_R_SPEED       (1u << 2)   /* low-speed protection (load and throttle floor) */
#define CG_ARB_R_BANK        (1u << 3)   /* bank-angle protection */
#define CG_ARB_R_EXPOSURE    (1u << 4)   /* bounded high-load exposure */
#define CG_ARB_R_SLEW        (1u << 5)   /* rate limit */
/* reason bits: why the controller has no authority */
#define CG_ARB_R_NO_STATE    (1u << 8)   /* no lane with a fresh PASS verdict and plausible state */
#define CG_ARB_R_CMD_INVALID (1u << 9)   /* non-finite, unrepresentable or implausible command */
#define CG_ARB_R_CMD_STALE   (1u << 10)  /* command older than cmd_max_age, or stamped in the future */
#define CG_ARB_R_CMD_REPLAY  (1u << 11)  /* command sequence did not advance */
#define CG_ARB_R_DWELL       (1u << 12)  /* re-engagement dwell after a fallback */
#define CG_ARB_R_CLOCK       (1u << 13)  /* frame time did not advance: ages cannot be computed */
/* informational */
#define CG_ARB_R_LANE_SWITCH (1u << 16)  /* active lane changed in this frame */

#define CG_ARB_R_LIMIT_MASK  0x3Fu
#define CG_ARB_R_CAUSE_MASK  0x3F00u

typedef struct {
    /* static box, NORMAL mode */
    int32_t nz_min_mg, nz_max_mg;      /* load factor */
    int32_t p_max_mdps;                /* |roll rate| */
    /* reduced box, ALTERNATE and FALLBACK modes (nz_min and throttle limits are shared) */
    int32_t alt_nz_max_mg, alt_p_max_mdps;
    int32_t thr_min_pm, thr_max_pm;    /* throttle, per mille */
    /* rate limits, per frame */
    int32_t nz_slew_mg, p_slew_mdps;
    /* angle-of-attack protection: the nz ceiling falls linearly from the box maximum at alpha_soft to
       nz_alpha_cap at alpha_prot and stays there above */
    int32_t alpha_soft_mdeg, alpha_prot_mdeg, nz_alpha_cap_mg;
    /* low-speed protection: below ias_min the nz ceiling is nz_alpha_cap and throttle >= thr_floor */
    int32_t ias_min_cmps, thr_floor_pm;
    /* bank protection: at |bank| >= bank_max the roll rate may not increase |bank| */
    int32_t bank_max_mdeg;
    /* bounded exposure: at most high_max_frames consecutive frames with nz > nz_high, then
       high_recover_frames frames with nz <= nz_high */
    int32_t nz_high_mg;
    uint32_t high_max_frames, high_recover_frames;
    /* freshness */
    int64_t verdict_max_age_ns;        /* frame time - verdict reference instant */
    int64_t cmd_max_age_ns;            /* frame time - command time */
    /* authority and reconfiguration */
    uint32_t reengage_frames;          /* consecutive clean frames before the controller regains authority */
    uint32_t lane_return_frames;       /* consecutive trusted frames of lane 0 before leaving lane 1 */
    /* pre-declared fallback command (must lie in the reduced box) */
    int32_t fb_nz_mg, fb_p_mdps, fb_thr_pm;
} cg_arb_config_t;

typedef struct {
    int32_t verdict;                   /* cg_arb_verdict_t of the latest closed window of this lane */
    int64_t verdict_t_ns;              /* reference instant of that window (frame time base) */
    int32_t state_valid;               /* 0 if any value was missing or could not be converted */
    int32_t alpha_mdeg, bank_mdeg, ias_cmps;
} cg_arb_lane_t;

typedef struct {
    int64_t t_ns;                      /* frame time (monotonic) */
    uint32_t cmd_seq;                  /* controller's output counter */
    int32_t cmd_valid;                 /* 0 if a value was non-finite or unrepresentable */
    int64_t cmd_t_ns;                  /* when the controller produced the command */
    int32_t cmd_nz_mg, cmd_p_mdps, cmd_thr_pm;
    cg_arb_lane_t lane[CG_ARB_LANES];
} cg_arb_input_t;

typedef struct {
    int32_t decision;                  /* cg_arb_decision_t */
    int32_t mode;                      /* cg_arb_mode_t */
    int32_t lane;                      /* lane whose state was used, -1 if none */
    uint32_t reasons;                  /* CG_ARB_R_* */
    int32_t nz_mg, p_mdps, thr_pm;     /* command to the actuators */
} cg_arb_output_t;

typedef struct {
    int32_t mode;                      /* mode of the last frame */
    int32_t lane;                      /* lane of the last frame, -1 if none */
    int32_t prev_nz_mg, prev_p_mdps, prev_thr_pm; /* last output */
    uint32_t clean_count;              /* consecutive frames with a trusted lane and a good command */
    uint32_t a_trusted_count;          /* consecutive frames with lane 0 trusted */
    uint32_t high_count;               /* consecutive frames with output nz > nz_high */
    uint32_t recover_count;            /* remaining frames of the exposure recovery */
    int32_t have_seq;
    uint32_t last_seq;
    int32_t have_t;
    int64_t last_t_ns;
    uint64_t frames;
} cg_arb_state_t;

void cg_arb_config_defaults(cg_arb_config_t *c);
/* 0 if the configuration is consistent (every limit non-empty, fallback inside the reduced box) */
int cg_arb_config_validate(const cg_arb_config_t *c, char *err, size_t errlen);
/* "[arbiter]" section of key = value lines, integers in the unit named by the key suffix
   (_mg, _mdeg, _mdps, _cmps, _pm, _frames, _ms). Unknown keys are errors. Validates. */
int cg_arb_config_parse_string(const char *text, cg_arb_config_t *c, char *err, size_t errlen);
int cg_arb_config_load(const char *path, cg_arb_config_t *c, char *err, size_t errlen);

/* start state: FALLBACK, previous output = fallback command, no lane */
void cg_arb_init(cg_arb_state_t *s, const cg_arb_config_t *c);
/* one control frame; total: every input gives an output inside the box of out->mode */
void cg_arb_step(const cg_arb_config_t *c, cg_arb_state_t *s, const cg_arb_input_t *in, cg_arb_output_t *out);

/* x * scale rounded half away from zero into [-limit, +limit]; 0 = ok, -1 = NaN, infinite or out of range */
int cg_arb_from_double(double x, double scale, int32_t limit, int32_t *out);

const char *cg_arb_decision_name(int32_t d);
const char *cg_arb_mode_name(int32_t m);
const char *cg_arb_verdict_name(int32_t v);
/* PASS / FAIL / INDETERMINATE / NONE -> cg_arb_verdict_t, -1 if unknown */
int cg_arb_verdict_parse(const char *text);
/* "BOX|ALPHA|..." ("-" if none) into buf; returns buf */
const char *cg_arb_reasons_text(uint32_t reasons, char *buf, size_t n);

#endif
