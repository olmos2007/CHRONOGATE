#!/usr/bin/env python3
"""Independent reference of the command arbiter, written from include/cg_arbiter.h (not translated
from arbiter/cg_arbiter.c line by line). One definition, two uses:

  * concrete: Python integers; tests/tools/test_arbiter_formal.py runs it frame by frame beside the C
    process (cg_arbiter_host) and requires the same output on every frame;
  * symbolic: z3 terms; the same test proves the arbiter's properties for every input and every state
    that satisfies the invariant (unbounded integers constrained to the C types' ranges).

The step function is written against a small backend (If / And / Or / Not / division) so that the
concrete and the symbolic runs execute literally the same code.
"""
import re

PASS, FAIL, INDETERMINATE, NONE = 1, 2, 3, 0
VERDICTS = {"NONE": NONE, "PASS": PASS, "FAIL": FAIL, "INDETERMINATE": INDETERMINATE}
NORMAL, ALTERNATE, FALLBACK_MODE = 0, 1, 2
ACCEPT, CLAMP, FALLBACK = 0, 1, 2
MODE_NAMES = ("NORMAL", "ALTERNATE", "FALLBACK")
DECISION_NAMES = ("ACCEPT", "CLAMP", "FALLBACK")

ALPHA_LIMIT, BANK_LIMIT, IAS_LIMIT = 90000, 180000, 40000
CMD_NZ_LIMIT, CMD_P_LIMIT, CMD_THR_LIMIT = 20000, 720000, 2000
U32 = 2 ** 32

REASON_BITS = {"BOX": 0, "ALPHA": 1, "SPEED": 2, "BANK": 3, "EXPOSURE": 4, "SLEW": 5, "NO_STATE": 8,
               "CMD_INVALID": 9, "CMD_STALE": 10, "CMD_REPLAY": 11, "DWELL": 12, "CLOCK": 13, "LANE_SWITCH": 16}
LIMIT_REASONS = ("BOX", "ALPHA", "SPEED", "BANK", "EXPOSURE", "SLEW")
CAUSE_REASONS = ("NO_STATE", "CMD_INVALID", "CMD_STALE", "CMD_REPLAY", "DWELL", "CLOCK")

CONFIG_KEYS = ("nz_min_mg", "nz_max_mg", "p_max_mdps", "alt_nz_max_mg", "alt_p_max_mdps", "thr_min_pm",
               "thr_max_pm", "nz_slew_mg", "p_slew_mdps", "alpha_soft_mdeg", "alpha_prot_mdeg", "nz_alpha_cap_mg",
               "ias_min_cmps", "thr_floor_pm", "bank_max_mdeg", "nz_high_mg", "high_max_frames",
               "high_recover_frames", "verdict_max_age_ms", "cmd_max_age_ms", "reengage_frames",
               "lane_return_frames", "fb_nz_mg", "fb_p_mdps", "fb_thr_pm")


def load_config(path):
    """Reads config/avionics/arbiter.conf: returns a dict with times in ns (keys *_ns)."""
    cfg, section = {}, None
    for n, raw in enumerate(open(path, encoding="utf-8"), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("["):
            section = line
            continue
        key, _, value = (x.strip() for x in line.partition("="))
        if section != "[arbiter]" or key not in CONFIG_KEYS or not re.fullmatch(r"-?\d+", value):
            raise ValueError(f"{path}:{n}: bad line {raw!r}")
        cfg[key] = int(value)
    for k in ("verdict_max_age_ms", "cmd_max_age_ms"):
        if k in cfg:
            cfg[k[:-3] + "_ns"] = cfg.pop(k) * 1_000_000
    return cfg


class Concrete:
    """Backend over Python ints and bools."""
    @staticmethod
    def If(c, a, b):
        return a if c else b

    @staticmethod
    def And(*xs):
        return all(xs)

    @staticmethod
    def Or(*xs):
        return any(xs)

    @staticmethod
    def Not(x):
        return not x

    @staticmethod
    def div(a, b):
        assert a >= 0 and b > 0
        return a // b


class Symbolic:
    """Backend over z3 terms (imported lazily so that the concrete model needs no solver)."""
    def __init__(self):
        import z3
        self.z3 = z3

    def If(self, c, a, b):
        return self.z3.If(c, a, b)

    def And(self, *xs):
        return self.z3.And(*xs)

    def Or(self, *xs):
        return self.z3.Or(*xs)

    def Not(self, x):
        return self.z3.Not(x)

    def div(self, a, b):
        return a / b  # z3 integer division; both operands non-negative where it is used


def init_state(c):
    return {"mode": FALLBACK_MODE, "lane": -1, "prev_nz": c["fb_nz_mg"], "prev_p": c["fb_p_mdps"],
            "prev_thr": c["fb_thr_pm"], "clean": 0, "acount": 0, "high": 0, "recover": 0,
            "have_seq": False, "last_seq": 0, "have_t": False, "last_t": 0}


def step(B, c, s, i):
    """One frame. s: state dict, i: input dict with keys t, seq, cmd_valid, cmd_t, nz, p, thr and
    lanes = [ {verdict, vt, valid, alpha, bank, ias}, {...} ]. Returns (output dict, next state dict, info)."""
    If, And, Or, Not = B.If, B.And, B.Or, B.Not

    def mn(a, b):
        return If(a < b, a, b)

    def mx(a, b):
        return If(a > b, a, b)

    def clamp(v, lo, hi):
        return If(v < lo, lo, If(v > hi, hi, v))

    def sat_inc(x):
        return If(x == U32 - 1, x, x + 1)

    def age_ok(now, then, max_age):
        return And(then <= now, now - then <= max_age)

    r = {}
    t = i["t"]
    clock_ok = Not(And(s["have_t"], t <= s["last_t"]))
    r["CLOCK"] = Not(clock_ok)

    def trusted(L):
        return And(clock_ok, L["verdict"] == PASS, L["valid"], age_ok(t, L["vt"], c["verdict_max_age_ns"]),
                   L["alpha"] >= -ALPHA_LIMIT, L["alpha"] <= ALPHA_LIMIT, L["bank"] >= -BANK_LIMIT,
                   L["bank"] <= BANK_LIMIT, L["ias"] >= 0, L["ias"] <= IAS_LIMIT)

    tr0, tr1 = trusted(i["lanes"][0]), trusted(i["lanes"][1])
    acount = If(tr0, sat_inc(s["acount"]), 0)
    active_trusted = Or(And(s["lane"] == 0, tr0), And(s["lane"] == 1, tr1))
    kept = If(And(s["lane"] == 1, tr0, acount >= c["lane_return_frames"]), 0, s["lane"])
    lane = If(active_trusted, kept, If(tr0, 0, If(tr1, 1, -1)))
    r["LANE_SWITCH"] = lane != s["lane"]

    plausible = And(i["cmd_valid"], i["nz"] >= -CMD_NZ_LIMIT, i["nz"] <= CMD_NZ_LIMIT, i["p"] >= -CMD_P_LIMIT,
                    i["p"] <= CMD_P_LIMIT, i["thr"] >= -CMD_THR_LIMIT, i["thr"] <= CMD_THR_LIMIT)
    d = (i["seq"] - s["last_seq"]) % U32
    replay = And(s["have_seq"], Not(And(d != 0, d < 2 ** 31)))
    bad_invalid, bad_stale = Not(plausible), Not(age_ok(t, i["cmd_t"], c["cmd_max_age_ns"]))
    cmd_bad = Or(bad_invalid, bad_stale, replay)
    clean = And(lane >= 0, Not(cmd_bad))
    clean_count = If(clean, sat_inc(s["clean"]), 0)

    no_state = lane < 0
    dwell = And(Not(no_state), Not(cmd_bad), s["mode"] == FALLBACK_MODE, clean_count < c["reengage_frames"])
    fallback = Or(no_state, cmd_bad, dwell)
    mode = If(fallback, FALLBACK_MODE, If(lane == 0, NORMAL, ALTERNATE))
    r["NO_STATE"] = no_state
    r["CMD_INVALID"], r["CMD_STALE"], r["CMD_REPLAY"] = bad_invalid, bad_stale, replay
    r["DWELL"] = dwell

    tn = If(fallback, c["fb_nz_mg"], i["nz"])
    tp = If(fallback, c["fb_p_mdps"], i["p"])
    tt = If(fallback, c["fb_thr_pm"], i["thr"])
    sn = s["prev_nz"] + clamp(tn - s["prev_nz"], -c["nz_slew_mg"], c["nz_slew_mg"])
    sp = s["prev_p"] + clamp(tp - s["prev_p"], -c["p_slew_mdps"], c["p_slew_mdps"])
    st = tt
    r["SLEW"] = Or(sn != tn, sp != tp)

    reduced = mode != NORMAL
    box_hi = If(reduced, c["alt_nz_max_mg"], c["nz_max_mg"])
    box_p = If(reduced, c["alt_p_max_mdps"], c["p_max_mdps"])
    r["BOX"] = Or(mn(sn, tn) < c["nz_min_mg"], mx(sn, tn) > box_hi, mn(sp, tp) < -box_p, mx(sp, tp) > box_p,
                  st < c["thr_min_pm"], st > c["thr_max_pm"])

    def pick(key):
        return If(lane == 1, i["lanes"][1][key], i["lanes"][0][key])

    has = lane >= 0
    a, ias, bank = pick("alpha"), pick("ias"), pick("bank")
    soft, prot, cap0 = c["alpha_soft_mdeg"], c["alpha_prot_mdeg"], c["nz_alpha_cap_mg"]
    in_soft = And(a > soft, a < prot)
    ramp = cap0 + B.div((box_hi - cap0) * If(in_soft, prot - a, 0), prot - soft)
    alpha_cap = If(a >= prot, cap0, If(in_soft, ramp, box_hi))
    low = And(has, ias < c["ias_min_cmps"])
    bank_hi, bank_lo = And(has, bank >= c["bank_max_mdeg"]), And(has, bank <= -c["bank_max_mdeg"])
    exposure = Or(s["recover"] > 0, s["high"] >= c["high_max_frames"])

    nz_hi = box_hi
    nz_hi = If(has, mn(nz_hi, alpha_cap), nz_hi)
    nz_hi = If(low, mn(nz_hi, cap0), nz_hi)
    nz_hi = If(exposure, mn(nz_hi, c["nz_high_mg"]), nz_hi)
    p_hi = If(bank_hi, mn(box_p, 0), box_p)
    p_lo = If(bank_lo, mx(-box_p, 0), -box_p)
    t_lo = If(low, mx(c["thr_min_pm"], c["thr_floor_pm"]), c["thr_min_pm"])
    r["ALPHA"] = And(has, mx(sn, tn) > alpha_cap)
    r["SPEED"] = And(low, Or(mx(sn, tn) > cap0, st < c["thr_floor_pm"]))
    r["BANK"] = Or(And(bank_hi, mx(sp, tp) > 0), And(bank_lo, mn(sp, tp) < 0))
    r["EXPOSURE"] = And(exposure, mx(sn, tn) > c["nz_high_mg"])

    on = clamp(sn, c["nz_min_mg"], nz_hi)
    op = clamp(sp, p_lo, p_hi)
    ot = clamp(st, t_lo, c["thr_max_pm"])
    same = And(on == i["nz"], op == i["p"], ot == i["thr"])
    decision = If(fallback, FALLBACK, If(same, ACCEPT, CLAMP))

    high = If(on > c["nz_high_mg"], sat_inc(s["high"]), 0)
    recover = If(exposure, If(s["recover"] > 0, s["recover"] - 1, c["high_recover_frames"] - 1), 0)
    out = {"decision": decision, "mode": mode, "lane": lane, "nz": on, "p": op, "thr": ot, "reasons": r}
    nxt = {"mode": mode, "lane": lane, "prev_nz": on, "prev_p": op, "prev_thr": ot, "clean": clean_count,
           "acount": acount, "high": high, "recover": recover,
           "have_seq": Or(s["have_seq"], Not(replay)), "last_seq": If(replay, s["last_seq"], i["seq"]),
           "have_t": Or(s["have_t"], clock_ok), "last_t": If(clock_ok, t, s["last_t"])}
    info = {"tr": (tr0, tr1), "nz_hi": nz_hi, "p_lo": p_lo, "p_hi": p_hi, "t_lo": t_lo, "exposure": exposure,
            "alpha": a, "ias": ias, "bank": bank, "fallback": fallback, "has": has, "clean_now": clean}
    return out, nxt, info


def reasons_int(r):
    return sum(1 << REASON_BITS[k] for k, v in r.items() if v)


def from_double(x, scale, limit):
    """Mirror of cg_arb_from_double on IEEE doubles: None if NaN, infinite or out of range."""
    if x != x or x > 1e300 or x < -1e300:
        return None
    y = x * scale
    if not (-limit <= y <= limit):
        return None
    r = int(y + 0.5) if y >= 0.0 else -int(-y + 0.5)
    return r if -limit <= r <= limit else None
