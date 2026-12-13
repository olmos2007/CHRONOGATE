/* Unit tests of the command arbiter (arbiter/cg_arbiter.c): configuration, every rule on a hand-made
 * frame sequence, the float boundary, and invariants over a seeded random fuzz. The full differential
 * check against the Python reference and the SMT proofs are in tests/tools/test_arbiter_formal.py. */
#include <math.h>
#include <string.h>

#include "cg_arbiter.h"
#include "cg_arbiter_wire.h"
#include "cg_test.h"

#define MS INT64_C(1000000)

static cg_arb_config_t g_cfg;

static cg_arb_input_t frame(int64_t t_ns, uint32_t seq, int32_t nz, int32_t p, int32_t thr)
{
    cg_arb_input_t in;
    memset(&in, 0, sizeof(in));
    in.t_ns = t_ns;
    in.cmd_seq = seq;
    in.cmd_valid = 1;
    in.cmd_t_ns = t_ns - 5 * MS;
    in.cmd_nz_mg = nz;
    in.cmd_p_mdps = p;
    in.cmd_thr_pm = thr;
    for (int i = 0; i < CG_ARB_LANES; ++i) {
        in.lane[i].verdict = CG_ARB_VERDICT_PASS;
        in.lane[i].verdict_t_ns = t_ns - 20 * MS;
        in.lane[i].state_valid = 1;
        in.lane[i].alpha_mdeg = 4000;
        in.lane[i].bank_mdeg = 0;
        in.lane[i].ias_cmps = 7000;
    }
    return in;
}

/* runs frames until the controller has authority (the initial dwell) */
static uint32_t engage(cg_arb_state_t *s, int64_t *t)
{
    cg_arb_output_t out;
    uint32_t seq = 1;
    for (uint32_t k = 0; k < g_cfg.reengage_frames; ++k) {
        cg_arb_input_t in = frame(*t, seq++, 1000, 0, 500);
        cg_arb_step(&g_cfg, s, &in, &out);
        if (k + 1u < g_cfg.reengage_frames) {
            CHECK(out.decision == CG_ARB_FALLBACK);
            CHECK(out.reasons & CG_ARB_R_DWELL);
        } else {
            CHECK(out.decision == CG_ARB_ACCEPT);
            CHECK(out.mode == CG_ARB_MODE_NORMAL);
        }
        *t += 20 * MS;
    }
    return seq;
}

static void test_config(void)
{
    char err[256];
    cg_arb_config_t c;
    cg_arb_config_defaults(&c);
    CHECK(cg_arb_config_validate(&c, err, sizeof(err)) == 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nnz_max_mg = 3000 # comment\nverdict_max_age_ms = 40\n", &c, err,
                                     sizeof(err)) == 0);
    CHECK(c.nz_max_mg == 3000);
    CHECK(c.verdict_max_age_ns == 40 * MS);
    CHECK(cg_arb_config_parse_string("[arbiter]\nnz_max = 3000\n", &c, err, sizeof(err)) != 0);
    CHECK(strstr(err, "unknown key") != NULL);
    CHECK(cg_arb_config_parse_string("nz_max_mg = 3000\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nalpha_soft_mdeg = 12000\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nfb_nz_mg = 2400\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nnz_slew_mg = 0\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nhigh_max_frames = -1\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[arbiter]\nnz_max_mg = 12x\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_parse_string("[other]\n", &c, err, sizeof(err)) != 0);
    CHECK(cg_arb_config_load("config/avionics/arbiter.conf", &c, err, sizeof(err)) == 0);
}

static void test_engage_accept_and_box(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out;
    int64_t t = 1000 * MS;
    cg_arb_init(&s, &g_cfg);
    CHECK(s.mode == CG_ARB_MODE_FALLBACK);
    uint32_t seq = engage(&s, &t);
    /* within every limit and the slew: passes unchanged */
    cg_arb_input_t in = frame(t, seq++, 1080, 1500, 700);
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_ACCEPT && out.nz_mg == 1080 && out.p_mdps == 1500 && out.thr_pm == 700);
    t += 20 * MS;
    /* 4 g: rate-limited, then held at the box */
    for (int k = 0; k < 30; ++k) {
        in = frame(t, seq++, 4000, 0, 700);
        cg_arb_step(&g_cfg, &s, &in, &out);
        CHECK(out.decision == CG_ARB_CLAMP);
        CHECK(out.reasons & CG_ARB_R_BOX);
        CHECK(out.nz_mg <= g_cfg.nz_max_mg);
        t += 20 * MS;
    }
    CHECK(out.nz_mg == g_cfg.nz_max_mg);
    /* throttle outside [0, 1000] */
    in = frame(t, seq++, 2500, 0, 1500);
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.thr_pm == 1000 && (out.reasons & CG_ARB_R_BOX));
}

static void test_alpha_speed_bank(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out;
    int64_t t = 0;
    cg_arb_init(&s, &g_cfg);
    uint32_t seq = engage(&s, &t);
    /* soft zone: alpha 10.5 deg -> ceiling 1000 + 1500 * 1500 / 3000 = 1750 mg */
    for (int k = 0; k < 20; ++k) {
        cg_arb_input_t in = frame(t, seq++, 2500, 0, 700);
        in.lane[0].alpha_mdeg = 10500;
        cg_arb_step(&g_cfg, &s, &in, &out);
        t += 20 * MS;
    }
    CHECK(out.nz_mg == 1750 && (out.reasons & CG_ARB_R_ALPHA));
    /* above alpha_prot: 1 g ceiling, at once (hard limit wins over the rate limit) */
    cg_arb_input_t in = frame(t, seq++, 2500, 0, 700);
    in.lane[0].alpha_mdeg = 12000;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.nz_mg == 1000 && out.decision == CG_ARB_CLAMP && (out.reasons & CG_ARB_R_ALPHA));
    t += 20 * MS;
    /* low speed: throttle floor and 1 g ceiling */
    in = frame(t, seq++, 1500, 0, 0);
    in.lane[0].ias_cmps = 4000;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.thr_pm == g_cfg.thr_floor_pm && out.nz_mg <= 1000 && (out.reasons & CG_ARB_R_SPEED));
    t += 20 * MS;
    /* bank at the limit: the roll rate may not increase it, either side */
    in = frame(t, seq++, 1000, 2000, 700);
    in.lane[0].bank_mdeg = 60000;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.p_mdps == 0 && (out.reasons & CG_ARB_R_BANK));
    t += 20 * MS;
    in = frame(t, seq++, 1000, -2000, 700);
    in.lane[0].bank_mdeg = 60000;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.p_mdps == -2000 && !(out.reasons & CG_ARB_R_BANK));
    t += 20 * MS;
    in = frame(t, seq++, 1000, -2000, 700);
    in.lane[0].bank_mdeg = -61000;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.p_mdps == 0 && (out.reasons & CG_ARB_R_BANK));
}

static void test_bad_commands_and_dwell(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out;
    int64_t t = 0;
    cg_arb_init(&s, &g_cfg);
    uint32_t seq = engage(&s, &t);
    cg_arb_input_t in = frame(t, seq++, 1000, 0, 500);
    in.cmd_valid = 0; /* NaN from the controller */
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_FALLBACK && (out.reasons & CG_ARB_R_CMD_INVALID));
    t += 20 * MS;
    in = frame(t, seq - 1u, 1000, 0, 500); /* same sequence again */
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_FALLBACK && (out.reasons & CG_ARB_R_CMD_REPLAY));
    t += 20 * MS;
    in = frame(t, seq++, 1000, 0, 500);
    in.cmd_t_ns = t - 61 * MS; /* older than cmd_max_age */
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_FALLBACK && (out.reasons & CG_ARB_R_CMD_STALE));
    t += 20 * MS;
    in = frame(t, seq++, 1000, 0, 500);
    in.cmd_t_ns = t + 1; /* from the future */
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.reasons & CG_ARB_R_CMD_STALE);
    t += 20 * MS;
    in = frame(t, seq++, 20001, 0, 500); /* implausible */
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.reasons & CG_ARB_R_CMD_INVALID);
    t += 20 * MS;
    /* authority only after reengage_frames clean frames */
    for (uint32_t k = 1; k <= g_cfg.reengage_frames; ++k) {
        in = frame(t, seq++, 1000, 0, 500);
        cg_arb_step(&g_cfg, &s, &in, &out);
        CHECK((out.decision == CG_ARB_FALLBACK) == (k < g_cfg.reengage_frames));
        t += 20 * MS;
    }
    /* sequence numbers wrap */
    s.last_seq = UINT32_MAX;
    in = frame(t, 0u, 1000, 0, 500);
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_ACCEPT);
}

static void test_no_state_and_reconfiguration(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out, out2;
    int64_t t = 0;
    cg_arb_init(&s, &g_cfg);
    uint32_t seq = engage(&s, &t);
    /* lane 0 loses its evidence: lane 1 in the same frame, reduced box */
    cg_arb_input_t in = frame(t, seq++, 2500, 30000, 700);
    in.lane[0].verdict = CG_ARB_VERDICT_INDETERMINATE;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.mode == CG_ARB_MODE_ALTERNATE && out.lane == 1 && (out.reasons & CG_ARB_R_LANE_SWITCH));
    CHECK(out.p_mdps <= g_cfg.alt_p_max_mdps && out.nz_mg <= g_cfg.alt_nz_max_mg);
    t += 20 * MS;
    /* both lanes without evidence (FAIL, stale PASS): fallback, and the command has no influence */
    cg_arb_state_t s2;
    in = frame(t, seq++, 2500, 30000, 700);
    in.lane[0].verdict = CG_ARB_VERDICT_FAIL;
    in.lane[1].verdict_t_ns = t - 61 * MS;
    s2 = s;
    cg_arb_step(&g_cfg, &s, &in, &out);
    in.cmd_nz_mg = -1000;
    in.cmd_p_mdps = -5000;
    in.cmd_thr_pm = 0;
    cg_arb_step(&g_cfg, &s2, &in, &out2);
    CHECK(out.decision == CG_ARB_FALLBACK && (out.reasons & CG_ARB_R_NO_STATE) && out.lane == -1);
    CHECK(out.nz_mg == out2.nz_mg && out.p_mdps == out2.p_mdps && out.thr_pm == out2.thr_pm);
    t += 20 * MS;
    /* lane 1 back: dwell, then ALTERNATE; lane 0 back: lane 1 kept until lane_return_frames */
    int alt_seen = 0;
    for (uint32_t k = 0; k < g_cfg.reengage_frames; ++k) {
        in = frame(t, seq++, 1000, 0, 600);
        in.lane[0].verdict = CG_ARB_VERDICT_INDETERMINATE;
        cg_arb_step(&g_cfg, &s, &in, &out);
        alt_seen |= out.mode == CG_ARB_MODE_ALTERNATE;
        t += 20 * MS;
    }
    CHECK(alt_seen && out.mode == CG_ARB_MODE_ALTERNATE);
    for (uint32_t k = 1; k <= g_cfg.lane_return_frames; ++k) {
        in = frame(t, seq++, 1000, 0, 600);
        cg_arb_step(&g_cfg, &s, &in, &out);
        CHECK(out.lane == (k < g_cfg.lane_return_frames ? 1 : 0));
        t += 20 * MS;
    }
    CHECK(out.mode == CG_ARB_MODE_NORMAL);
    /* frame time not advancing: no ages, no trust */
    in = frame(t - 20 * MS, seq++, 1000, 0, 600);
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.decision == CG_ARB_FALLBACK && (out.reasons & CG_ARB_R_CLOCK) && (out.reasons & CG_ARB_R_NO_STATE));
    /* implausible state values make a PASS lane untrusted */
    in = frame(t + 20 * MS, seq++, 1000, 0, 600);
    in.lane[0].ias_cmps = -1;
    in.lane[1].alpha_mdeg = 90001;
    cg_arb_step(&g_cfg, &s, &in, &out);
    CHECK(out.reasons & CG_ARB_R_NO_STATE);
}

static void test_exposure(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out;
    int64_t t = 0;
    cg_arb_init(&s, &g_cfg);
    uint32_t seq = engage(&s, &t);
    uint32_t run = 0, max_run = 0, capped_after = 0;
    int capping = 0;
    for (int k = 0; k < 400; ++k) {
        cg_arb_input_t in = frame(t, seq++, 2500, 0, 800);
        cg_arb_step(&g_cfg, &s, &in, &out);
        if (out.nz_mg > g_cfg.nz_high_mg) {
            run++;
            if (capping) capping = 0;
        } else {
            if (run == g_cfg.high_max_frames) capping = 1;
            run = 0;
            if (capping) capped_after++;
        }
        if (run > max_run) max_run = run;
        t += 20 * MS;
    }
    CHECK_EQ_U64(max_run, g_cfg.high_max_frames);
    CHECK(capped_after >= g_cfg.high_recover_frames);
}

static void test_from_double(void)
{
    int32_t v = 7;
    CHECK(cg_arb_from_double(NAN, 1000.0, 20000, &v) == -1 && v == 7);
    CHECK(cg_arb_from_double(INFINITY, 1000.0, 20000, &v) == -1);
    CHECK(cg_arb_from_double(-INFINITY, 1000.0, 20000, &v) == -1);
    CHECK(cg_arb_from_double(1e308, 1000.0, 20000, &v) == -1);
    CHECK(cg_arb_from_double(20.0005, 1000.0, 20000, &v) == -1);
    CHECK(cg_arb_from_double(20.0, 1000.0, 20000, &v) == 0 && v == 20000);
    CHECK(cg_arb_from_double(-0.0, 1000.0, 20000, &v) == 0 && v == 0);
    CHECK(cg_arb_from_double(2.5, 1000.0, 20000, &v) == 0 && v == 2500);
    CHECK(cg_arb_from_double(-1.0005, 1000.0, 20000, &v) == 0 && (v == -1001 || v == -1000));
    CHECK(cg_arb_from_double(0.0004, 1000.0, 20000, &v) == 0 && v == 0);
    CHECK(cg_arb_from_double(4.9e-324, 1000.0, 20000, &v) == 0 && v == 0);
}

static uint64_t g_rng = 0x9E3779B97F4A7C15u;
static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
static int32_t pick(int32_t lo, int32_t hi)
{
    return lo + (int32_t)(rnd() % (uint64_t)((int64_t)hi - lo + 1));
}

static void test_fuzz_invariants(void)
{
    cg_arb_state_t s;
    cg_arb_output_t out;
    int64_t t = 0;
    int box_ok = 1, nostate_ok = 1, accept_ok = 1, exposure_ok = 1;
    uint32_t run = 0;
    cg_arb_init(&s, &g_cfg);
    for (int k = 0; k < 200000; ++k) {
        cg_arb_input_t in = frame(t, (uint32_t)rnd(), pick(-25000, 25000), pick(-800000, 800000), pick(-2500, 2500));
        if (rnd() % 4u) in.cmd_seq = s.last_seq + (uint32_t)(rnd() % 3u);
        in.cmd_valid = (int32_t)(rnd() % 8u != 0u);
        in.cmd_t_ns = t - (int64_t)(rnd() % (100u * 1000000u));
        int any_trust = 0;
        for (int i = 0; i < CG_ARB_LANES; ++i) {
            in.lane[i].verdict = (int32_t)(rnd() % 4u);
            if (rnd() % 2u) in.lane[i].verdict = CG_ARB_VERDICT_PASS;
            in.lane[i].verdict_t_ns = t - (int64_t)(rnd() % (100u * 1000000u));
            in.lane[i].state_valid = (int32_t)(rnd() % 8u != 0u);
            in.lane[i].alpha_mdeg = pick(-5000, 20000);
            in.lane[i].bank_mdeg = pick(-90000, 90000);
            in.lane[i].ias_cmps = pick(2000, 9000);
            any_trust |= in.lane[i].verdict == CG_ARB_VERDICT_PASS && in.lane[i].state_valid &&
                         t - in.lane[i].verdict_t_ns <= g_cfg.verdict_max_age_ns;
        }
        cg_arb_step(&g_cfg, &s, &in, &out);
        const int reduced = out.mode != CG_ARB_MODE_NORMAL;
        const int32_t hi = reduced ? g_cfg.alt_nz_max_mg : g_cfg.nz_max_mg;
        const int32_t ph = reduced ? g_cfg.alt_p_max_mdps : g_cfg.p_max_mdps;
        box_ok &= out.nz_mg >= g_cfg.nz_min_mg && out.nz_mg <= hi && out.p_mdps >= -ph && out.p_mdps <= ph &&
                  out.thr_pm >= g_cfg.thr_min_pm && out.thr_pm <= g_cfg.thr_max_pm;
        if (!any_trust) nostate_ok &= out.decision == CG_ARB_FALLBACK && out.lane == -1;
        if (out.decision == CG_ARB_ACCEPT)
            accept_ok &= out.nz_mg == in.cmd_nz_mg && out.p_mdps == in.cmd_p_mdps && out.thr_pm == in.cmd_thr_pm;
        run = out.nz_mg > g_cfg.nz_high_mg ? run + 1u : 0u;
        exposure_ok &= run <= g_cfg.high_max_frames;
        t += (int64_t)(rnd() % 40u) * MS + 1;
    }
    CHECK(box_ok);
    CHECK(nostate_ok);
    CHECK(accept_ok);
    CHECK(exposure_ok);
}

/* the shared frame conversion used by the host process and the QNX resource manager */
static void test_wire(void)
{
    cg_arb_wire_req_t req;
    cg_arb_input_t in;
    cg_arb_state_t s;
    char line[CG_ARB_WIRE_LINE_MAX];
    char text[256];
    cg_arb_init(&s, &g_cfg);

    strcpy(line, "100000000,7,95000000,1.08,-1.5,0.7,PASS,80000000,4.5,-10,62.25,FAIL,,nan,0,61");
    CHECK(cg_arb_wire_parse_line(line, &req) == 0);
    CHECK(req.version == CG_ARB_WIRE_VERSION && req.flags == 0u && req.cmd_seq == 7u);
    cg_arb_wire_to_input(&req, &s, &in);
    CHECK(in.t_ns == 100 * MS && in.cmd_t_ns == 95 * MS && in.cmd_valid == 1);
    CHECK(in.cmd_nz_mg == 1080 && in.cmd_p_mdps == -1500 && in.cmd_thr_pm == 700);
    CHECK(in.lane[0].verdict == CG_ARB_VERDICT_PASS && in.lane[0].verdict_t_ns == 80 * MS);
    CHECK(in.lane[0].state_valid == 1 && in.lane[0].alpha_mdeg == 4500 && in.lane[0].bank_mdeg == -10000);
    CHECK(in.lane[0].ias_cmps == 6225);
    CHECK(in.lane[1].verdict == CG_ARB_VERDICT_FAIL && in.lane[1].state_valid == 0);
    CHECK(in.lane[1].alpha_mdeg == 0 && in.lane[1].ias_cmps == 0);

    /* a missing command value invalidates the whole command */
    strcpy(line, "100000000,7,95000000,,-1.5,0.7,PASS,80000000,4.5,-10,62.25,PASS,80000000,4,0,61");
    CHECK(cg_arb_wire_parse_line(line, &req) == 0);
    cg_arb_wire_to_input(&req, &s, &in);
    CHECK(in.cmd_valid == 0 && in.cmd_p_mdps == 0 && in.cmd_thr_pm == 0);

    /* malformed lines and unknown versions: no trusted lane, and a frame time that does not advance */
    const char *bad[] = {"", "1,2,3", "100000000,7,95000000,1,0,0.5,PASS,8,4,0,61,PASS,8,4,0,61,extra",
                         "100000000,-7,95000000,1,0,0.5,PASS,8,4,0,61,PASS,8,4,0,61",
                         "100000000,7,95000000,1,0,0.5,GOOD,8,4,0,61,PASS,8,4,0,61",
                         "1e8,7,95000000,1,0,0.5,PASS,8,4,0,61,PASS,8,4,0,61",
                         "100000000,7,95000000,1,0,0.5,PASS,8x,4,0,61,PASS,8,4,0,61"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        strcpy(line, bad[i]);
        CHECK(cg_arb_wire_parse_line(line, &req) != 0);
        CHECK((req.flags & CG_ARB_WIRE_PROTOCOL_ERROR) != 0u);
        cg_arb_wire_to_input(&req, &s, &in);
        CHECK(in.t_ns == 0 && in.lane[0].state_valid == 0 && in.lane[1].state_valid == 0 && in.cmd_valid == 0);
    }
    s.have_t = 1;
    s.last_t_ns = 5 * MS;
    strcpy(line, "100000000,7,95000000,1,0,0.5,PASS,80000000,4,0,61,PASS,80000000,4,0,61");
    CHECK(cg_arb_wire_parse_line(line, &req) == 0);
    req.version = 2u;
    cg_arb_wire_to_input(&req, &s, &in);
    CHECK(in.t_ns == 5 * MS && in.cmd_valid == 0 && in.lane[0].state_valid == 0);

    /* the reply record and its text form */
    cg_arb_output_t out;
    cg_arb_wire_rep_t rep;
    memset(&out, 0, sizeof(out));
    out.decision = CG_ARB_CLAMP;
    out.mode = CG_ARB_MODE_ALTERNATE;
    out.lane = 1;
    out.nz_mg = 1500;
    out.p_mdps = -2000;
    out.thr_pm = 600;
    out.reasons = CG_ARB_R_BOX | CG_ARB_R_LANE_SWITCH;
    cg_arb_wire_reply(&out, 42u, &rep);
    CHECK(rep.version == CG_ARB_WIRE_VERSION && rep.frame == 42u && rep.reasons == out.reasons);
    CHECK(cg_arb_wire_format_reply(&rep, text, sizeof(text)) > 0);
    CHECK(strncmp(text, "42,CLAMP,ALTERNATE,1,1500,-2000,600,0x10001,", 44) == 0);
}

int main(void)
{
    cg_arb_config_defaults(&g_cfg);
    RUN(test_wire);
    RUN(test_config);
    RUN(test_engage_accept_and_box);
    RUN(test_alpha_speed_bank);
    RUN(test_bad_commands_and_dwell);
    RUN(test_no_state_and_reconfiguration);
    RUN(test_exposure);
    RUN(test_from_double);
    RUN(test_fuzz_invariants);
    TEST_MAIN_END("arbiter");
}
