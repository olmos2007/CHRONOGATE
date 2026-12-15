#!/usr/bin/env python3
"""Offline log advisor (tools/log_advisor.py): the model's rules, then the committed QNX runs.

    test_log_advisor.py [WORK]

Needs numpy. Model rules: chi-square quantiles against tabulated values; FoundationSpec and step()
refuse bad input (zero tolerance, NaN centre, wrong length) and treat NaN as missing (fewer degrees of
freedom, no update from an all-missing step); a gated step changes neither A nor S; the original
four-step scenario (signal, algorithm and environment collapse at step 3) flags step 3 and not the
return to the goal at step 4; a persistent step change becomes REGIME_SHIFT and its end RECOVERED;
on Gaussian noise the CRITICAL and WARNING rates are near their nominal 0.1 % and 5 %; the verdict
axes never disagree (GOAL_MISSED only with calm dynamics, a goal reason iff the goal axis is MISSED,
ADAPTING only while relearning).
Committed runs (docs/qnx_evidence/2026-12-14_catch_up, QNX 8.0 in QEMU): normal against the n1
calibration has no incident; clock_offset has its incident over the injected skew, naming 'time', and
is back to baseline after it; lost_candidate's first incident comes before its first INDETERMINATE
window; the run directories are not modified; the CLI writes JSON and refuses a calibration run with
other sources and an unknown goal."""
import hashlib
import json
import os
import subprocess
import sys
import tempfile

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import analyze_run as ar  # noqa: E402
import log_advisor as la  # noqa: E402

WORK = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="log_advisor_")
os.makedirs(WORK, exist_ok=True)
EVIDENCE = os.path.join(ROOT, "docs", "qnx_evidence", "2026-12-14_catch_up")
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:3000])


def raises(fn, exc=ValueError):
    try:
        fn()
    except exc:
        return True
    return False


# ---------------------------------------------------------------- chi-square
for q, k, want in ((0.95, 7, 14.067), (0.999, 7, 24.322), (0.95, 1, 3.841), (0.999, 1, 10.828),
                   (0.95, 2, 5.991), (0.5, 3, 2.366)):
    got = la.chi2_ppf(q, k)
    expect(abs(got - want) < 2e-3, f"chi2 quantile {q} dof {k} = {got:.3f} (table {want})")

# ---------------------------------------------------------------- input validation
expect(raises(lambda: la.FoundationSpec(np.zeros(3), np.array([1.0, 0.0, 1.0]))), "zero tolerance refused")
expect(raises(lambda: la.FoundationSpec(np.array([np.nan, 0, 0]), np.ones(3))), "NaN centre refused")
expect(raises(lambda: la.FoundationSpec(np.zeros(3), np.ones(4))), "length mismatch refused")
spec3 = la.FoundationSpec(np.zeros(3), np.ones(3), ("a", "b", "c"))
core3 = la.AdaptiveCore(spec3)
expect(raises(lambda: core3.step(np.zeros(4))), "step with the wrong length refused")
expect(raises(lambda: la.AdaptiveCore(spec3, forgetting=1.0)), "forgetting factor 1 refused")
core3.step(np.zeros(3))
a_before = core3.A.copy()
out = core3.step(np.full(3, np.nan))
expect(out["phase"] == "no_data" and np.array_equal(a_before, core3.A), "all-missing step: no_data, A unchanged")
out = core3.step(np.array([0.1, np.nan, -0.2]))
expect(out["dof"] == 2 and np.isnan(out["innovation"][1]), "one missing value: dof 2, its innovation missing")

# ---------------------------------------------------------------- the original four-step scenario
NAMES7 = ("physics", "time", "signal", "technology", "algorithm", "environment", "process")
spec = la.FoundationSpec(np.array([100.0, 0.1, 500.0, 0.95, 0.95, 1.0, 0.90]),
                         np.array([5.0, 0.01, 50.0, 0.05, 0.05, 0.1, 0.05]), NAMES7)
target = np.array([102.0, 0.1, 510.0, 0.96, 0.98, 1.0, 0.92])
core = la.AdaptiveCore(spec, forgetting=0.92)
adv = la.ExplainableAdvisor(spec, target_raw=target, goal_tolerance_z=1.5)
stream = [np.array([100.0, 0.10, 500.0, 0.95, 0.95, 1.00, 0.90]),
          np.array([101.0, 0.10, 505.0, 0.95, 0.96, 1.00, 0.91]),
          np.array([102.0, 0.10, 120.0, 0.94, 0.80, 0.65, 0.85]),
          np.array([102.0, 0.10, 510.0, 0.96, 0.98, 1.00, 0.92])]
reps = []
for t, packet in enumerate(stream):
    if t == 2:
        a_before, s_before = core.A.copy(), core.S.copy()
    o = core.step(packet)
    if t == 2:
        gated_unchanged = o["gated"] and np.array_equal(a_before, core.A) and np.array_equal(s_before, core.S)
    reps.append(adv.evaluate(o))
verdicts = [r["verdict"] for r in reps]
expect(verdicts[2] == "CRITICAL_ANOMALY", f"step 3 (collapse) is CRITICAL_ANOMALY: {verdicts}")
expect(gated_unchanged, "the gated step changed neither A nor S")
expect(any("signal" in e for e in reps[2]["explanations"][:3]), "step 3 names signal among the top reasons",
       reps[2]["explanations"])
expect(verdicts[3] in ("OK", "GOAL_MISSED", "WARNING_DRIFT") and reps[3]["dynamics"] != "CRITICAL",
       f"step 4 (back at the goal) is not flagged as an anomaly: {verdicts[3]}, d2 {reps[3]['mahalanobis_sq']}")
expect(reps[3]["goal"] == "MET", f"step 4 meets the goal: {reps[3]['goal']}")

# ---------------------------------------------------------------- Gaussian noise, regime shift, recovery
rng = np.random.default_rng(7)
n = 7
mix = np.eye(n) + 0.3 * rng.standard_normal((n, n)) / np.sqrt(n)


def noise(T):
    x = np.zeros((T, n))
    for t in range(1, T):
        x[t] = 0.4 * x[t - 1] + rng.standard_normal(n) @ mix.T
    return x


cal = noise(600)
spec_g, a0, p0, s0, _ = la.calibrate(cal, NAMES7, [1e-6] * n)
core = la.AdaptiveCore(spec_g, 0.95, A0=a0, P0=p0, S0=s0, regime_after=8, relearn=8)
adv = la.ExplainableAdvisor(spec_g)
test = noise(4000)
v = [adv.evaluate(core.step(x))["verdict"] for x in test]
crit, warn = v.count("CRITICAL_ANOMALY") / len(v), v.count("WARNING_DRIFT") / len(v)
expect(crit < 0.006, f"Gaussian noise: CRITICAL rate {100 * crit:.2f} % (nominal 0.1 %)")
expect(0.02 < warn < 0.10, f"Gaussian noise: WARNING rate {100 * warn:.1f} % (nominal 5 %)")

core = la.AdaptiveCore(spec_g, 0.95, A0=a0, P0=p0, S0=s0, regime_after=8, relearn=8)
seq = noise(200)
seq[60:120, 2] += 12.0 * spec_g.tolerances[2]
v = [adv.evaluate(core.step(x))["verdict"] for x in seq]
expect(v[60:67] == ["CRITICAL_ANOMALY"] * 7 and v[67] == "REGIME_SHIFT",
       f"step change: 7 CRITICAL then REGIME_SHIFT at the 8th: {v[58:70]}")
expect(v[68:120].count("CRITICAL_ANOMALY") <= 2, f"the new regime is not flagged again: {v[68:120].count('CRITICAL_ANOMALY')}")
expect("RECOVERED" in v[120:124], f"the end of the change is RECOVERED within 4 steps: {v[118:126]}")
expect(v[124:].count("CRITICAL_ANOMALY") <= 2, "after recovery the baseline holds")

# ---------------------------------------------------------------- consistency of the two axes
spec_c = la.FoundationSpec(np.zeros(n), np.ones(n), NAMES7)
core = la.AdaptiveCore(spec_c, 0.9, regime_after=3, relearn=3)
adv = la.ExplainableAdvisor(spec_c, target_raw=np.where(np.arange(n) % 2 == 0, 0.5, np.nan), goal_tolerance_z=1.5)
bad = []
for t in range(1500):
    x = rng.standard_normal(n) * (4.0 if t % 97 < 3 else 1.0) + (6.0 if 500 < t < 540 else 0.0)
    x[rng.random(n) < 0.1] = np.nan
    o = core.step(x)
    r = adv.evaluate(o)
    goal_reason = any(e.startswith("goal:") for e in r["explanations"])
    if goal_reason != (r["goal"] == "MISSED"):
        bad.append((t, "goal reason vs axis"))
    if r["verdict"] == "GOAL_MISSED" and r["dynamics"] != "OK":
        bad.append((t, "GOAL_MISSED with non-calm dynamics"))
    if r["verdict"] == "ADAPTING" and o["phase"] != "relearn":
        bad.append((t, "ADAPTING outside relearn"))
    if r["verdict"] == "OK" and (r["goal"] == "MISSED" or r["dynamics"] != "OK"):
        bad.append((t, "OK with a miss"))
    if r["dynamics"] == "CRITICAL" and r["verdict"] not in ("CRITICAL_ANOMALY", "REGIME_SHIFT", "WARMUP"):
        bad.append((t, f"CRITICAL dynamics shown as {r['verdict']}"))
expect(not bad, "1500 steps: the verdict, the dynamics axis and the goal axis never disagree", bad[:5])


# ---------------------------------------------------------------- committed QNX runs
def digest(d):
    h = hashlib.sha256()
    for name in sorted(os.listdir(d)):
        with open(os.path.join(d, name), "rb") as f:
            h.update(name.encode() + f.read())
    return h.hexdigest()


ep = os.path.join(EVIDENCE, "episodes")
if not os.path.isdir(os.path.join(ep, "lost_candidate")):
    expect(False, f"committed QNX runs present under {EVIDENCE}")
else:
    before = {s: digest(os.path.join(ep, s)) for s in ("normal", "clock_offset", "lost_candidate")}
    n1 = ar.load_run(os.path.join(EVIDENCE, "gate", "n1"), "qnx")
    res = la.analyse(ar.load_run(os.path.join(ep, "normal"), "qnx"), n1)
    expect(not res["incidents"], f"QNX normal vs n1 calibration: no incident ({len(res['isolated_alarms_s'])} isolated)",
           res["incidents"])
    res = la.analyse(ar.load_run(os.path.join(ep, "clock_offset"), "qnx"), n1)
    inc = res["incidents"]
    expect(len(inc) == 1 and inc[0]["start_s"] <= 2.1 and inc[0]["end_s"] >= 3.9 and "time" in inc[0]["foundations"],
           "QNX clock_offset: one incident over the injected skew (2.0-4.0 s) naming 'time'", inc)
    expect(inc and inc[0]["recovered_s"] is not None and inc[0]["recovered_s"] <= 4.5,
           "QNX clock_offset: back to baseline right after the fault", inc)
    expect(inc and inc[0]["arbiter_windows"].get("FAIL", 0) >= 19, "the incident spans the arbiter's FAIL windows", inc)
    res = la.analyse(ar.load_run(os.path.join(ep, "lost_candidate"), "qnx"))
    expect(res["first_incident_s"] is not None and res["first_incident_s"] < res["first_fail_or_indeterminate_window_s"],
           f"QNX lost_candidate: first incident {res['first_incident_s']} s before the first INDETERMINATE window "
           f"{res['first_fail_or_indeterminate_window_s']} s")
    after = {s: digest(os.path.join(ep, s)) for s in before}
    expect(before == after, "the run directories are not modified")

    tool = os.path.join(ROOT, "tools", "log_advisor.py")
    out_json = os.path.join(WORK, "clock_offset.advisor.json")
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "clock_offset"), "--mode", "qnx",
                        "--calibration", os.path.join(EVIDENCE, "gate", "n1"), "--json", out_json],
                       capture_output=True, text=True)
    ok = p.returncode == 0 and os.path.exists(out_json)
    if ok:
        with open(out_json, encoding="utf-8") as f:
            j = json.load(f)
        ok = j["schema"] == la.SCHEMA and j["incidents"] and j["experimental"] is True
    expect(ok, "CLI: exit 0 and a JSON report", p.stdout + p.stderr)
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "lost_candidate"), "--mode", "qnx",
                        "--calibration", os.path.join(ep, "normal")], capture_output=True, text=True)
    expect(p.returncode == 2 and "other sources" in p.stderr, "CLI: calibration run with other sources refused",
           p.stdout + p.stderr)
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "normal"), "--mode", "qnx", "--goal", "speed=1"],
                       capture_output=True, text=True)
    expect(p.returncode == 2 and "unknown foundation" in p.stderr, "CLI: unknown goal refused", p.stdout + p.stderr)

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
