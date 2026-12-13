#!/usr/bin/env python3
"""Command arbiter: the C process against an independent reference, and SMT proofs of its rules.

    test_arbiter_formal.py diff CG_ARBITER_HOST CONFIG [SEQUENCES]
    test_arbiter_formal.py stream CG_ARBITER_HOST CONFIG [SEQUENCES]
    test_arbiter_formal.py frames CONFIG OUT_DIR [SEQUENCES]
    test_arbiter_formal.py check EXPECTED.csv ACTUAL.csv
    test_arbiter_formal.py smt CONFIG

diff  Drives cg_arbiter_host (the real process, through its line protocol) and tools/arbiter_model.py
      (written from the header, not from the C) with the same seeded random frame sequences: values
      near every threshold, NaN / infinite / empty / out-of-range fields, clock steps backwards,
      replayed and wrapping sequence numbers, stale and future stamps, malformed lines. Every output
      field of every frame must be equal.
stream  One long frame file (one arbiter state from start to end, a line longer than the protocol
      limit included) run through the process in batch mode; its answers must equal the reference's.
frames  Writes that frame file and the reference's answers (frames.csv, expected.csv) for a target run:
      qnx/cg_arbiter/target_check.sh feeds frames.csv to the QNX resource manager and to the host
      process on the target; `check` compares any answer file with expected.csv (first 8 fields).
smt   With z3, proves for the shipped envelope and four variants, for every state satisfying the
      invariant and every input in the C types' ranges: the invariant is inductive and holds at start;
      the output stays in the mode's box; no trusted lane means FALLBACK; the lane used is trusted; the
      command's values cannot influence a FALLBACK output or (without a trusted lane) the next state;
      the AoA, speed and bank protections and the exposure cap hold; the rate limit holds whenever the
      previous output is still allowed; ACCEPT means output == command, CLAMP names a limit, FALLBACK
      names a cause; authority returns only after the dwell; lane 0 is resumed only after its dwell.
      A bounded unrolling checks the exposure rule end to end on a small variant. Exit 77 without z3.
"""
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import arbiter_model as M  # noqa: E402
from arbiter_client import ArbiterProcess, format_request  # noqa: E402

MS = 1_000_000


# ---------------------------------------------------------------- differential test

def model_parse(fields):
    """What cg_arbiter_host makes of one request: an input dict, or None for a protocol error."""
    if len(fields) != 16:
        return None

    def i64(s):
        try:
            if s.strip() != s or not s or s.lstrip("+-") == "" or not s.lstrip("+-").isdigit():
                return None
            v = int(s)
            return v if -2 ** 63 <= v < 2 ** 63 else None
        except ValueError:
            return None

    def value(s, scale, limit):
        if s == "":
            return None
        try:
            x = float(s)
        except ValueError:
            return None
        return M.from_double(x, scale, limit)

    t, seq, cmd_t = i64(fields[0]), i64(fields[1]), i64(fields[2])
    if t is None or cmd_t is None or seq is None or fields[1].startswith("-") or not 0 <= seq < 2 ** 32:
        return None
    vals = [value(fields[3], 1000.0, M.CMD_NZ_LIMIT), value(fields[4], 1000.0, M.CMD_P_LIMIT),
            value(fields[5], 1000.0, M.CMD_THR_LIMIT)]
    inp = {"t": t, "seq": seq, "cmd_t": cmd_t, "cmd_valid": all(v is not None for v in vals),
           "nz": vals[0] or 0, "p": vals[1] or 0, "thr": vals[2] or 0, "lanes": []}
    for base in (6, 11):
        f = fields[base:base + 5]
        if f[0] not in M.VERDICTS:
            return None
        vt = i64(f[1])
        if vt is None and f[1] != "":
            return None
        lv = [value(f[2], 1000.0, M.ALPHA_LIMIT), value(f[3], 1000.0, M.BANK_LIMIT), value(f[4], 100.0, M.IAS_LIMIT)]
        inp["lanes"].append({"verdict": M.VERDICTS[f[0]], "vt": vt if vt is not None else 0,
                             "valid": vt is not None and all(v is not None for v in lv),
                             "alpha": lv[0] or 0, "bank": lv[1] or 0, "ias": lv[2] or 0})
    return inp


def protocol_error_input(state):
    lane = {"verdict": M.NONE, "vt": 0, "valid": False, "alpha": 0, "bank": 0, "ias": 0}
    return {"t": state["last_t"] if state["have_t"] else 0, "seq": 0, "cmd_t": 0, "cmd_valid": False,
            "nz": 0, "p": 0, "thr": 0, "lanes": [dict(lane), dict(lane)]}


def near(rng, points, spread):
    return rng.choice(points) + rng.uniform(-spread, spread)


def special(rng, x, q):
    if rng.random() < q:
        return rng.choice([float("nan"), float("inf"), float("-inf"), None, 1e9, -1e9])
    return x


def random_request(rng, c, t, seq, q, intent):
    """One random request with disturbance probability q: returns the line (possibly malformed) and the
    next (t, seq). Values cluster around every threshold of the envelope."""
    def odd():
        return rng.random() < q

    t += (rng.choice([rng.randrange(0, 40 * MS), 0, -rng.randrange(1, 30 * MS)]) if odd() else 20 * MS)
    seq = (seq + (rng.choice([0, 2, 1000, 2 ** 31, 2 ** 32 - 1]) if odd() else 1)) % 2 ** 32
    cmd_t = t - (rng.choice([rng.randrange(0, 100 * MS), -rng.randrange(1, 5 * MS), c["cmd_max_age_ns"],
                             c["cmd_max_age_ns"] + 1]) if odd() else rng.randrange(0, 30 * MS))
    def val(normal, extreme, spread, scale_q=1.0):
        pts = extreme if rng.random() < q * scale_q else normal
        return special(rng, near(rng, pts, spread), q / 4)

    if rng.random() < 0.01 or not intent:
        intent.update(nz=rng.choice([1.0, 1.2, 2.3, 2.45, 0.5]), p=rng.choice([0.0, 5.0, -8.0, 25.0]),
                      thr=rng.choice([0.5, 0.7, 0.9]), smooth=rng.random() < 0.6)
    nz = val([1.0, 1.5, c["nz_max_mg"] / 1000, c["alt_nz_max_mg"] / 1000, c["nz_high_mg"] / 1000, 3.0,
              c["nz_min_mg"] / 1000], [20.0, -20.0, 4.0], 0.3)
    p = val([0.0, 10.0, c["p_max_mdps"] / 1000, -c["alt_p_max_mdps"] / 1000, 60.0], [720.0, -720.0], 5.0)
    thr = val([0.0, 0.5, 0.8, 1.0, c["thr_floor_pm"] / 1000, 1.2], [-2.0, 2.0], 0.05)
    if intent["smooth"] and not odd():
        nz, p, thr = intent["nz"] + rng.uniform(-0.02, 0.02), intent["p"], intent["thr"]
    lanes = []
    for _ in range(2):
        verdict = rng.choice(["FAIL", "INDETERMINATE", "NONE"]) if odd() else "PASS"
        vt = (rng.choice([t - rng.randrange(0, 70 * MS), t - c["verdict_max_age_ns"], t - c["verdict_max_age_ns"] - 1,
                          t + rng.randrange(1, 5 * MS), None]) if odd() else t - rng.randrange(0, 40 * MS))
        alpha = val([c["alpha_soft_mdeg"] / 1000, c["alpha_prot_mdeg"] / 1000, 4.0, 6.0, 15.0], [90.0, -90.0], 1.5)
        bank = val([0.0, 20.0, c["bank_max_mdeg"] / 1000, -c["bank_max_mdeg"] / 1000], [180.0, -180.0], 3.0)
        ias = val([c["ias_min_cmps"] / 100, 70.0, 60.0], [0.0, 400.0], 2.0)
        if intent["smooth"] and not odd():
            alpha, bank, ias = rng.uniform(4.0, 6.0), 10.0, 70.0
        lanes.append((verdict, vt, alpha, bank, ias))
    line = format_request(t, seq, cmd_t, nz, p, thr, lanes)
    r = rng.random()
    if r < q / 10:
        line = line.rsplit(",", 1)[0]                 # wrong field count
    elif r < q / 5:
        line = line.replace(",", ",x", 1)             # malformed integer
    elif r < q / 4:
        line = line.replace("PASS", "MAYBE", 1) if "PASS" in line else line + ",extra"
    return line, t, seq


def run_diff(binary, config, sequences):
    c = M.load_config(config)
    rng = random.Random(20261213)
    frames = mismatches = protocol_errors = 0
    counts = {"ACCEPT": 0, "CLAMP": 0, "FALLBACK": 0}
    reasons_seen = 0
    for n in range(sequences):
        proc = ArbiterProcess(binary, config)
        state = M.init_state(c)
        t, seq = rng.randrange(0, 10 ** 12), rng.randrange(0, 2 ** 32)
        q = (0.0, 0.005, 0.02, 0.08, 0.3)[n % 5]
        intent = {}
        for _ in range(300):
            line, t, seq = random_request(rng, c, t, seq, q, intent)
            got = proc.raw(line)
            inp = model_parse(line.split(","))
            if inp is None:
                protocol_errors += 1
                inp = protocol_error_input(state)
            out, state, _ = M.step(M.Concrete, c, state, inp)
            want = (M.DECISION_NAMES[out["decision"]], M.MODE_NAMES[out["mode"]], out["lane"], out["nz"], out["p"],
                    out["thr"], M.reasons_int(out["reasons"]))
            have = (got["decision"], got["mode"], got["lane"], got["nz_mg"], got["p_mdps"], got["thr_pm"],
                    got["reasons_hex"])
            frames += 1
            counts[have[0]] += 1
            reasons_seen |= have[6]
            if want != have:
                mismatches += 1
                if mismatches <= 5:
                    print(f"MISMATCH sequence {n} frame {frames}: {line}\n  C     {have}\n  model {want}")
        rc, err = proc.close()
        if rc not in (0, 1):
            print(f"arbiter process exit {rc}: {err}")
            return 1
    missing = [k for k, b in M.REASON_BITS.items() if not reasons_seen & (1 << b)]
    print(f"diff: {frames} frames in {sequences} sequences, {mismatches} mismatches, {protocol_errors} protocol "
          f"errors; decisions {counts}; reasons never produced: {missing or 'none'}")
    ok = mismatches == 0 and protocol_errors > 0 and all(counts.values()) and not missing
    print("arbiter_diff: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


# ---------------------------------------------------------------- frame files (host batch run, target run)

def stream_lines(c, sequences, seed=20261214):
    """One continuous frame stream: the sequences of the differential test without restarts."""
    rng = random.Random(seed)
    t, seq = rng.randrange(0, 10 ** 12), rng.randrange(0, 2 ** 32)
    lines = []
    for n in range(sequences):
        q = (0.0, 0.005, 0.02, 0.08, 0.3)[n % 5]
        intent = {}
        for _ in range(300):
            line, t, seq = random_request(rng, c, t, seq, q, intent)
            lines.append(line)
        if n == sequences // 2:
            lines.append("1," * 600 + "1")              # longer than the protocol limit
    return lines


def expected_answers(c, lines):
    state = M.init_state(c)
    answers = []
    for n, line in enumerate(lines, start=1):
        inp = model_parse(line.split(",")) if len(line) <= 1024 else None
        if inp is None:
            inp = protocol_error_input(state)
        out, state, _ = M.step(M.Concrete, c, state, inp)
        answers.append(f"{n},{M.DECISION_NAMES[out['decision']]},{M.MODE_NAMES[out['mode']]},{out['lane']},"
                       f"{out['nz']},{out['p']},{out['thr']},0x{M.reasons_int(out['reasons']):05x}")
    return answers


def check_answers(expected, actual_text):
    actual = [",".join(x.split(",")[:8]) for x in actual_text.splitlines() if x.strip()]
    bad = [i for i, (a, b) in enumerate(zip(expected, actual)) if a != b]
    for i in bad[:5]:
        print(f"MISMATCH frame {i + 1}:\n  expected {expected[i]}\n  actual   {actual[i]}")
    if len(actual) != len(expected):
        print(f"MISMATCH: {len(actual)} answers for {len(expected)} frames")
    print(f"check: {len(expected)} frames, {len(bad)} mismatches")
    return 0 if not bad and len(actual) == len(expected) else 1


def run_stream(binary, config, sequences):
    import subprocess
    c = M.load_config(config)
    lines = stream_lines(c, sequences)
    proc = subprocess.run([binary, "-c", config], input="\n".join(lines) + "\n", capture_output=True, text=True)
    if proc.returncode not in (0, 1):
        print(f"arbiter process exit {proc.returncode}: {proc.stderr}")
        return 1
    rc = check_answers(expected_answers(c, lines), proc.stdout)
    print("arbiter_stream: " + ("PASS" if rc == 0 else "FAIL"))
    return rc


def write_frames(config, out_dir, sequences):
    c = M.load_config(config)
    lines = stream_lines(c, sequences)
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "frames.csv"), "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(os.path.join(out_dir, "expected.csv"), "w") as f:
        f.write("\n".join(expected_answers(c, lines)) + "\n")
    print(f"frames: {len(lines)} frames written to {out_dir}/frames.csv with the reference answers in expected.csv")
    return 0


# ---------------------------------------------------------------- SMT proofs

def variants(base):
    v1 = dict(base, high_max_frames=3, high_recover_frames=2, reengage_frames=3, lane_return_frames=2)
    v2 = dict(base, reengage_frames=0, lane_return_frames=0, nz_slew_mg=1, p_slew_mdps=1)
    v3 = dict(base, nz_min_mg=-3000, nz_max_mg=9000, alt_nz_max_mg=4000, nz_alpha_cap_mg=500, nz_high_mg=7000,
              fb_nz_mg=500, alpha_soft_mdeg=-2000, alpha_prot_mdeg=1, high_recover_frames=1, thr_min_pm=100,
              thr_floor_pm=100, fb_thr_pm=100)
    v4 = dict(base, alt_nz_max_mg=base["nz_max_mg"], alt_p_max_mdps=base["p_max_mdps"], high_max_frames=1,
              verdict_max_age_ns=0, cmd_max_age_ns=0, bank_max_mdeg=1)
    return [("shipped", base), ("small-dwell", v1), ("zero-dwell", v2), ("wide", v3), ("tight", v4)]


def run_smt(config):
    try:
        import z3
    except ImportError:
        print("arbiter_smt: SKIPPED (python package z3-solver not installed)")
        return 77
    B = M.Symbolic()
    I32, I64 = (-2 ** 31, 2 ** 31 - 1), (-2 ** 63, 2 ** 63 - 1)

    def rng_(x, lo_hi):
        return z3.And(x >= lo_hi[0], x <= lo_hi[1])

    def sym_state(tag):
        s = {k: z3.Int(f"{tag}_{k}") for k in ("mode", "lane", "prev_nz", "prev_p", "prev_thr", "clean", "acount",
                                                "high", "recover", "last_seq", "last_t")}
        s["have_seq"], s["have_t"] = z3.Bool(f"{tag}_have_seq"), z3.Bool(f"{tag}_have_t")
        return s

    def sym_input(tag):
        i = {k: z3.Int(f"{tag}_{k}") for k in ("t", "seq", "cmd_t", "nz", "p", "thr")}
        i["cmd_valid"] = z3.Bool(f"{tag}_cmd_valid")
        i["lanes"] = []
        for L in range(2):
            lane = {k: z3.Int(f"{tag}_l{L}_{k}") for k in ("verdict", "vt", "alpha", "bank", "ias")}
            lane["valid"] = z3.Bool(f"{tag}_l{L}_valid")
            i["lanes"].append(lane)
        return i

    def input_ranges(i):
        parts = [rng_(i["t"], I64), rng_(i["cmd_t"], I64), rng_(i["seq"], (0, 2 ** 32 - 1))]
        parts += [rng_(i[k], I32) for k in ("nz", "p", "thr")]
        for lane in i["lanes"]:
            parts += [rng_(lane["vt"], I64)] + [rng_(lane[k], I32) for k in ("verdict", "alpha", "bank", "ias")]
        return z3.And(*parts)

    def inv(c, s):
        normal = s["mode"] == M.NORMAL
        hi = z3.If(normal, c["nz_max_mg"], c["alt_nz_max_mg"])
        ph = z3.If(normal, c["p_max_mdps"], c["alt_p_max_mdps"])
        return z3.And(
            s["mode"] >= 0, s["mode"] <= 2, s["lane"] >= -1, s["lane"] <= 1,
            z3.Implies(s["mode"] != M.FALLBACK_MODE,
                       z3.And(s["lane"] >= 0, (s["mode"] == M.NORMAL) == (s["lane"] == 0),
                              s["clean"] >= c["reengage_frames"])),
            s["prev_nz"] >= c["nz_min_mg"], s["prev_nz"] <= hi, s["prev_p"] >= -ph, s["prev_p"] <= ph,
            s["prev_thr"] >= c["thr_min_pm"], s["prev_thr"] <= c["thr_max_pm"],
            rng_(s["clean"], (0, 2 ** 32 - 1)), rng_(s["acount"], (0, 2 ** 32 - 1)),
            s["high"] >= 0, s["high"] <= c["high_max_frames"],
            s["recover"] >= 0, s["recover"] <= c["high_recover_frames"] - 1,
            z3.Implies(s["recover"] > 0, s["high"] == 0), z3.Implies(s["high"] > 0, s["prev_nz"] > c["nz_high_mg"]),
            rng_(s["last_seq"], (0, 2 ** 32 - 1)), rng_(s["last_t"], I64),
            z3.Implies(z3.Not(s["have_seq"]), s["last_seq"] == 0))

    def concrete_state_term(st):
        return {k: (z3.BoolVal(v) if isinstance(v, bool) else z3.IntVal(v)) for k, v in st.items()}

    results = []

    def prove(name, cname, premise, claim):
        solver = z3.Solver()
        solver.set("timeout", 120000)
        solver.add(premise, z3.Not(claim))
        r = solver.check()
        ok = r == z3.unsat
        results.append((cname, name, ok))
        if not ok:
            print(f"  [{cname}] {name}: {'COUNTEREXAMPLE' if r == z3.sat else r}")
            if r == z3.sat:
                print("   ", solver.model())
        return ok

    base = M.load_config(config)
    for cname, c in variants(base):
        s, i, j = sym_state("s"), sym_input("i"), sym_input("j")
        out, nxt, info = M.step(B, c, s, i)
        R = out["reasons"]
        pre = z3.And(inv(c, s), input_ranges(i))
        # trust as the header states it, written here independently of the model's own definition
        def spec_trusted(L):
            return z3.And(z3.Not(z3.And(s["have_t"], i["t"] <= s["last_t"])), L["verdict"] == M.PASS, L["valid"],
                          L["vt"] <= i["t"], i["t"] - L["vt"] <= c["verdict_max_age_ns"],
                          z3.And(L["alpha"] >= -90000, L["alpha"] <= 90000, L["bank"] >= -180000,
                                 L["bank"] <= 180000, L["ias"] >= 0, L["ias"] <= 40000))
        tr0, tr1 = spec_trusted(i["lanes"][0]), spec_trusted(i["lanes"][1])
        normal = out["mode"] == M.NORMAL
        hi = z3.If(normal, c["nz_max_mg"], c["alt_nz_max_mg"])
        ph = z3.If(normal, c["p_max_mdps"], c["alt_p_max_mdps"])

        vac = z3.Solver()
        vac.add(pre)
        results.append((cname, "premise satisfiable (proofs not vacuous)", vac.check() == z3.sat))
        prove("invariant holds at start", cname, z3.BoolVal(True), inv(c, concrete_state_term(M.init_state(c))))
        prove("invariant is inductive", cname, pre, inv(c, nxt))
        prove("output inside the box of its mode", cname, pre,
              z3.And(out["nz"] >= c["nz_min_mg"], out["nz"] <= hi, out["p"] >= -ph, out["p"] <= ph,
                     out["thr"] >= c["thr_min_pm"], out["thr"] <= c["thr_max_pm"]))
        prove("no trusted lane -> FALLBACK without a lane", cname, pre,
              z3.Implies(z3.And(z3.Not(tr0), z3.Not(tr1)),
                         z3.And(out["decision"] == M.FALLBACK, out["lane"] == -1, R["NO_STATE"])))
        prove("the lane used is trusted", cname, pre,
              z3.And(z3.Implies(out["lane"] == 0, tr0), z3.Implies(out["lane"] == 1, tr1)))
        # j: the same frame with arbitrary command values and validity
        same_frame = z3.And([j[k] == i[k] for k in ("t", "seq", "cmd_t")] +
                            [j["lanes"][L][k] == i["lanes"][L][k] for L in range(2)
                             for k in ("verdict", "vt", "alpha", "bank", "ias", "valid")])
        out_j, nxt_j, _ = M.step(B, c, s, j)
        prove("FALLBACK output does not depend on the command", cname,
              z3.And(pre, input_ranges(j), same_frame),
              z3.Implies(z3.And(out["mode"] == M.FALLBACK_MODE, out_j["mode"] == M.FALLBACK_MODE),
                         z3.And(out["nz"] == out_j["nz"], out["p"] == out_j["p"], out["thr"] == out_j["thr"])))
        prove("without a trusted lane the command changes nothing", cname,
              z3.And(pre, input_ranges(j), same_frame),
              z3.Implies(z3.And(z3.Not(tr0), z3.Not(tr1)),
                         z3.And([out[k] == out_j[k] for k in ("decision", "mode", "lane", "nz", "p", "thr")] +
                                [nxt[k] == nxt_j[k] for k in nxt])))
        a = info["alpha"]
        prove("AoA protection", cname, pre,
              z3.Implies(z3.And(info["has"], a >= c["alpha_prot_mdeg"]), out["nz"] <= c["nz_alpha_cap_mg"]))
        soft, prot, cap0 = c["alpha_soft_mdeg"], c["alpha_prot_mdeg"], c["nz_alpha_cap_mg"]
        prove("AoA soft ceiling", cname, pre,
              z3.Implies(z3.And(info["has"], a > soft, a < prot),
                         (out["nz"] - cap0) * (prot - soft) <= (hi - cap0) * (prot - a)))
        prove("low-speed protection", cname, pre,
              z3.Implies(z3.And(info["has"], info["ias"] < c["ias_min_cmps"]),
                         z3.And(out["thr"] >= c["thr_floor_pm"], out["nz"] <= cap0)))
        prove("bank protection", cname, pre,
              z3.And(z3.Implies(z3.And(info["has"], info["bank"] >= c["bank_max_mdeg"]), out["p"] <= 0),
                     z3.Implies(z3.And(info["has"], info["bank"] <= -c["bank_max_mdeg"]), out["p"] >= 0)))
        prove("exposure cap after high_max_frames", cname, pre,
              z3.Implies(z3.Or(s["high"] >= c["high_max_frames"], s["recover"] > 0), out["nz"] <= c["nz_high_mg"]))
        prove("rate limit while the previous output is allowed", cname, pre,
              z3.And(z3.Implies(z3.And(s["prev_nz"] >= c["nz_min_mg"], s["prev_nz"] <= info["nz_hi"]),
                                z3.And(out["nz"] - s["prev_nz"] <= c["nz_slew_mg"],
                                       s["prev_nz"] - out["nz"] <= c["nz_slew_mg"])),
                     z3.Implies(z3.And(s["prev_p"] >= info["p_lo"], s["prev_p"] <= info["p_hi"]),
                                z3.And(out["p"] - s["prev_p"] <= c["p_slew_mdps"],
                                       s["prev_p"] - out["p"] <= c["p_slew_mdps"]))))
        limit_any = z3.Or(*[R[k] for k in M.LIMIT_REASONS])
        cause_any = z3.Or(*[R[k] for k in ("NO_STATE", "CMD_INVALID", "CMD_STALE", "CMD_REPLAY", "DWELL")])
        prove("decision semantics", cname, pre,
              z3.And(z3.Implies(out["decision"] == M.ACCEPT,
                                z3.And(out["nz"] == i["nz"], out["p"] == i["p"], out["thr"] == i["thr"])),
                     z3.Implies(out["decision"] == M.CLAMP,
                                z3.And(z3.Or(out["nz"] != i["nz"], out["p"] != i["p"], out["thr"] != i["thr"]),
                                       limit_any)),
                     (out["decision"] == M.FALLBACK) == (out["mode"] == M.FALLBACK_MODE),
                     z3.Implies(out["decision"] == M.FALLBACK, cause_any)))
        prove("authority only with a good command and a trusted lane", cname, pre,
              z3.Implies(out["decision"] != M.FALLBACK,
                         z3.And(i["cmd_valid"], z3.Not(R["CMD_STALE"]), z3.Not(R["CMD_REPLAY"]),
                                z3.Or(tr0, tr1))))
        prove("authority returns only after the dwell", cname, pre,
              z3.Implies(z3.And(s["mode"] == M.FALLBACK_MODE, out["mode"] != M.FALLBACK_MODE),
                         nxt["clean"] >= c["reengage_frames"]))
        prove("lane 0 resumed only after its dwell", cname, pre,
              z3.Implies(z3.And(s["lane"] == 1, out["lane"] == 0, tr1), nxt["acount"] >= c["lane_return_frames"]))

    # bounded unrolling of the exposure rule on the small variant: never high_max + 1 consecutive frames above
    # nz_high, and after high_max of them at least high_recover frames at or below it
    cname, c = variants(base)[1]
    D, R_ = c["high_max_frames"], c["high_recover_frames"]
    s = sym_state("u0")
    pre = [inv(c, s)]
    highs = []
    for k in range(D + R_ + 1):
        i = sym_input(f"u{k}")
        pre.append(input_ranges(i))
        out, s, _ = M.step(B, c, s, i)
        highs.append(out["nz"] > c["nz_high_mg"])
    too_long = z3.Or(*[z3.And(*highs[k:k + D + 1]) for k in range(len(highs) - D)])
    short_rest = z3.Or(*[z3.And(z3.Not(highs[k - 1]) if k > 0 else z3.BoolVal(True), *highs[k:k + D],
                                z3.Or(*highs[k + D:k + D + R_]))
                         for k in range(0, len(highs) - D - R_ + 1)])
    vac = z3.Solver()
    vac.add(z3.And(*pre), *highs[:D])
    results.append((cname, "unrolled premise satisfiable with high_max high frames", vac.check() == z3.sat))
    prove(f"exposure, {len(highs)} unrolled frames", cname, z3.And(*pre), z3.Not(z3.Or(too_long, short_rest)))

    failed = [r for r in results if not r[2]]
    print(f"arbiter_smt: {len(results) - len(failed)} of {len(results)} properties proved "
          f"({len(variants(base))} envelopes)")
    for cname, name, _ in failed:
        print(f"  NOT PROVED [{cname}] {name}")
    print("arbiter_smt: " + ("PASS" if not failed else "FAIL"))
    return 0 if not failed else 1


def main():
    if len(sys.argv) >= 4 and sys.argv[1] == "diff":
        return run_diff(sys.argv[2], sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 200)
    if len(sys.argv) >= 4 and sys.argv[1] == "stream":
        return run_stream(sys.argv[2], sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 100)
    if len(sys.argv) >= 4 and sys.argv[1] == "frames":
        return write_frames(sys.argv[2], sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 100)
    if len(sys.argv) == 4 and sys.argv[1] == "check":
        with open(sys.argv[2]) as f:
            expected = [x for x in f.read().splitlines() if x.strip()]
        with open(sys.argv[3]) as f:
            return check_answers(expected, f.read())
    if len(sys.argv) == 3 and sys.argv[1] == "smt":
        return run_smt(sys.argv[2])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
