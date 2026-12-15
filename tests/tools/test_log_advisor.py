#!/usr/bin/env python3
"""Offline log advisor (tools/log_advisor.py): the model's rules, then the committed QNX runs.

    test_log_advisor.py [WORK]

Needs numpy. Model rules: chi-square quantiles against tabulated values; FoundationSpec and step()
refuse bad input (zero tolerance, NaN centre, wrong length) and treat NaN as missing (fewer degrees of
freedom, no update from an all-missing step); a gated step changes neither A nor S; the original
four-step scenario (signal, algorithm and environment collapse at step 3) flags step 3 and not the
return to the goal at step 4; a persistent step change becomes REGIME_SHIFT, then SHIFTED (never OK)
until its end is RECOVERED; a slow ramp that the model follows is BASELINE_DRIFT to the end (and passes
as normal with the level watch off); a declared second baseline makes MODE_CHANGE, not an anomaly; the
operator's accept_regime is the only other way to a new baseline;
on Gaussian noise the CRITICAL and WARNING rates are near their nominal 0.1 % and 5 %; the verdict
axes never disagree (GOAL_MISSED only with calm dynamics, a goal reason iff the goal axis is MISSED,
ADAPTING only while relearning).
Committed runs (docs/qnx_evidence/2026-12-14_catch_up, QNX 8.0 in QEMU): normal against the n1
calibration has no incident; clock_offset has its incident over the injected skew, naming 'time', and
is back to baseline after it; lost_candidate's first incident comes before its first INDETERMINATE
window; calibration on faulty bins or on a faulty run is refused unless forced; the cause hypotheses
name GPS for clock_offset and NODE_C_ARM for distributed_nodes, and vibration's growing frame age is a
gradual drift to the end of the run; SYNTHETIC telemetry beside the normal run (a power step, a slow
temperature drift, a temperature jump) makes physics measured and is found and classified; the run
directories are not modified; the CLI writes JSON and refuses a calibration run with other sources, an
unknown goal and an unclean calibration."""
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
expect("OK" not in v[68:120] and v[68:120].count("SHIFTED") >= 45,
       f"the new regime is never accepted as normal: SHIFTED {v[68:120].count('SHIFTED')} of 52, OK {v[68:120].count('OK')}")
expect("RECOVERED" in v[120:124], f"the end of the change is RECOVERED within 4 steps: {v[118:126]}")
expect(v[124:].count("CRITICAL_ANOMALY") <= 2, "after recovery the baseline holds")

# ---------------------------------------------------------------- no silent new normal
# A slow ramp (0.03 sigma per step on one quantity) never surprises the adaptive model; the level watch
# still sees it. With the watch switched off (drift_k huge) the ramp passes as normal: that was the gap.
ramp = noise(500)
ramp[100:, 3] += 0.03 * np.arange(400) * spec_g.tolerances[3]
for k, label in ((1e9, "without the level watch"), (3.0, "with the level watch")):
    core = la.AdaptiveCore(spec_g, 0.95, A0=a0, P0=p0, S0=s0, regime_after=8, relearn=8, drift_k=k)
    v = [adv.evaluate(core.step(x))["verdict"] for x in ramp]
    alarms = sum(x in la.ALARM for x in v[400:])
    if k > 1e6:
        expect(alarms <= 5, f"slow ramp {label}: the model follows it as normal ({alarms} alarms in the last 100 steps)")
    else:
        first = next((t for t, x in enumerate(v) if x == "BASELINE_DRIFT"), None)
        expect(first is not None and 150 < first < 260 and "OK" not in v[first + 20:] and alarms == 100,
               f"slow ramp {label}: BASELINE_DRIFT from step {first} (3 sigma at step 200) to the end, "
               f"never OK once past the threshold")

# A declared operating mode: a change that the second baseline explains is a MODE_CHANGE, not an anomaly,
# and the steps in that mode are calm; going back is a MODE_CHANGE to the calibrated baseline.
mode_cal = noise(600)
mode_cal[:, 2] += 12.0 * spec_g.tolerances[2]
_, ma, mp, ms, minfo = la.calibrate(mode_cal, NAMES7, [1e-6] * n, spec=spec_g)
core = la.AdaptiveCore(spec_g, 0.95, A0=a0, P0=p0, S0=s0, regime_after=8, relearn=8, name="normal")
core.add_baseline("high load", ma, mp, ms, (minfo["level_centre_z"], minfo["level_scale_z"]))
seq = noise(200)
seq[60:120, 2] += 12.0 * spec_g.tolerances[2]
reps_m = [adv.evaluate(core.step(x)) for x in seq]
v = [r["verdict"] for r in reps_m]
expect(v[60] == "MODE_CHANGE" and reps_m[60]["mode"] == "high load", f"declared mode: step 60 is MODE_CHANGE: {v[58:63]}")
expect(sum(x in la.ALARM for x in v[61:120]) <= 2, f"inside the declared mode no alarm: {sum(x in la.ALARM for x in v[61:120])}")
expect("MODE_CHANGE" in v[120:123] and reps_m[v.index("MODE_CHANGE", 120)]["mode"] == "normal",
       f"back to the calibrated baseline as MODE_CHANGE: {v[118:124]}")

# The operator's decision: accept_regime turns the shifted regime into a baseline; nothing else does.
core = la.AdaptiveCore(spec_g, 0.95, A0=a0, P0=p0, S0=s0, regime_after=8, relearn=8)
seq = noise(200)
seq[60:120, 2] += 12.0 * spec_g.tolerances[2]
v = []
for t, x in enumerate(seq):
    if t == 90:
        expect(core.mode is None, "before the operator's decision the core is shifted")
        core.accept_regime("accepted at step 90")
    r = adv.evaluate(core.step(x))
    v.append(r["verdict"])
expect(v[80:90].count("SHIFTED") >= 8 and sum(x in la.ALARM for x in v[90:120]) <= 2,
       f"accepted regime: SHIFTED before step 90, calm after: {v[86:94]}")
expect("MODE_CHANGE" in v[120:123], f"leaving the accepted regime is a MODE_CHANGE back: {v[118:124]}")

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

    # Calibration guard: a self-calibration over the injected skew (bins 0-39 = 0-4 s) is refused, and
    # only an explicit flag forces it.
    co = ar.load_run(os.path.join(ep, "clock_offset"), "qnx")
    try:
        la.analyse(co, warmup=40)
        refused = ""
    except ValueError as exc:
        refused = str(exc)
    expect("FAIL" in refused, "calibration on the faulty bins is refused", refused)
    forced = la.analyse(co, warmup=40, allow_unclean=True)
    expect(forced["calibration_check"]["status"] == "FORCED" and forced["calibration_check"]["reasons"],
           "--allow-unclean-calibration forces it and says why")
    try:
        la.analyse(ar.load_run(os.path.join(ep, "normal"), "qnx"), co)
        refused = ""
    except ValueError as exc:
        refused = str(exc)
    expect("FAIL" in refused, "a faulty run as the calibration run is refused", refused)

    # Cause hypotheses on the committed runs.
    hyp = {h["hypothesis"]: h for h in la.analyse(co, n1)["incidents"][0]["hypotheses"]}
    expect(hyp["error of one sensor or its link"]["status"] == "CONSISTENT"
           and "GPS" in hyp["error of one sensor or its link"]["evidence"],
           "clock_offset: consistent with an error of GPS (the skewed source)", hyp)
    expect(hyp["gradual drift or ageing"]["status"] == "NOT_SUPPORTED"
           and hyp["data corruption"]["status"] == "NOT_SUPPORTED"
           and hyp["fault in the monitored system or its transport"]["status"] == "CONSISTENT",
           "clock_offset: abrupt, no data corruption, consistent with a fault", hyp)
    dn = la.analyse(ar.load_run(os.path.join(ep, "distributed_nodes"), "qnx"))
    hyp = {h["hypothesis"]: h for h in dn["incidents"][-1]["hypotheses"]}
    expect("NODE_C_ARM" in hyp["error of one sensor or its link"]["evidence"]
           and hyp["error of one sensor or its link"]["status"] == "CONSISTENT",
           "distributed_nodes: consistent with an error of NODE_C_ARM (the node that left)", hyp)
    vb = la.analyse(ar.load_run(os.path.join(ep, "vibration"), "qnx"))
    hyp = {h["hypothesis"]: h for h in vb["incidents"][0]["hypotheses"]} if vb["incidents"] else {}
    expect(vb["incidents"] and vb["incidents"][0]["start_s"] < 1.0 and vb["incidents"][0]["open_at_end_of_run"]
           and vb["verdict_counts"].get("BASELINE_DRIFT", 0) > 100
           and hyp["gradual drift or ageing"]["status"] == "CONSISTENT",
           "vibration: the frame age grows all run long; a gradual drift, flagged to the end, not a new normal",
           vb["incidents"][:1])
    modes = la.analyse(co, n1, modes=[(ar.load_run(os.path.join(ep, "normal"), "qnx"), None)])
    hyp = {h["hypothesis"]: h for h in modes["incidents"][0]["hypotheses"]}
    expect(modes["operating_modes"] == ["normal"] and len(modes["incidents"]) == 1
           and hyp["operating mode change"]["status"] == "NOT_SUPPORTED",
           "a declared normal mode does not explain the skew", modes["incidents"])

    # Measured telemetry. SYNTHETIC: no committed run has a power meter, so the telemetry below is generated
    # beside the real QNX runs (12 W with 0.15 W noise, 45 C with 0.1 C noise, a sample every 10 ms).
    def telemetry(r, path, seed, fault=None):
        g = np.random.default_rng(seed)
        span = (max(e["arrival_ns"] for e in r["events"]) - min(e["arrival_ns"] for e in r["events"])) / 1e9
        energy = 0.0
        with open(path, "w", encoding="utf-8") as f:
            f.write("t_s,power_w,energy_j,temp_c\n")
            for k in range(int(span / 0.01) + 1):
                t = k * 0.01
                pw = 12.0 + 0.15 * g.standard_normal() + (3.0 if fault == "power" and 2.0 <= t < 4.0 else 0.0)
                temp = 45.0 + 0.1 * g.standard_normal() + (0.6 * (t - 2.0) if fault == "drift" and t >= 2.0 else 0.0) \
                    + (4.0 if fault == "jump" and t >= 5.0 else 0.0)
                energy += pw * 0.01
                f.write(f"{t:.3f},{pw:.4f},{energy:.4f},{temp:.3f}\n")
        return la.read_physical(path)

    normal = ar.load_run(os.path.join(ep, "normal"), "qnx")
    cal_phys = telemetry(n1, os.path.join(WORK, "n1.telemetry.csv"), 1)
    tel = {}
    for fault in (None, "power", "drift", "jump"):
        tel[fault] = la.analyse(normal, n1, physical=telemetry(normal, os.path.join(WORK, f"normal.{fault}.csv"), 2, fault),
                                cal_physical=cal_phys)
    keys = [q["key"] for q in tel[None]["quantities"]]
    expect(tel[None]["physics_source"].startswith("measured") and "compute" in keys and "phys:temp_c" in keys
           and not tel[None]["incidents"],
           f"telemetry: physics is measured power, CPU time moves to 'compute', no incident ({keys})")
    inc = tel["power"]["incidents"]
    hyp = {h["hypothesis"]: h["status"] for h in inc[0]["hypotheses"]} if inc else {}
    expect(len(inc) == 1 and inc[0]["start_s"] <= 2.1 and inc[0]["end_s"] >= 3.9 and inc[0]["foundations"][0] == "physics"
           and inc[0]["arbiter_windows"].keys() == {"PASS"} and inc[0]["recovered_s"] is not None,
           "telemetry: a +3 W step at 2-4 s is one incident led by measured power, with every window PASS", inc)
    expect(hyp.get("error of one sensor or its link") == "NOT_SUPPORTED" and hyp.get("gradual drift or ageing") == "NOT_SUPPORTED",
           "telemetry: power meter and energy counter moved together, abruptly: not one sensor, not ageing", hyp)
    inc = tel["drift"]["incidents"]
    hyp = {h["hypothesis"]: h["status"] for h in inc[0]["hypotheses"]} if inc else {}
    expect(len(inc) == 1 and inc[0]["open_at_end_of_run"] and tel["drift"]["verdict_counts"].get("BASELINE_DRIFT", 0) > 20
           and hyp.get("gradual drift or ageing") == "CONSISTENT" and hyp.get("change of the environment") == "CONSISTENT",
           "telemetry: a slow temperature drift (0.6 C/s from 2 s) is a BASELINE_DRIFT to the end, gradual", inc)
    inc = tel["jump"]["incidents"]
    hyp = {h["hypothesis"]: h["status"] for h in inc[0]["hypotheses"]} if inc else {}
    expect(len(inc) == 1 and hyp.get("error of one sensor or its link") == "CONSISTENT"
           and hyp.get("change of the environment") == "NOT_SUPPORTED",
           "telemetry: a 4 C jump in one bin with steady power points at the sensor (thermal inertia)", inc)
    expect(raises(lambda: la.analyse(normal, n1, physical=cal_phys)),
           "telemetry for the run without telemetry for the calibration run is refused")
    bad_csv = os.path.join(WORK, "bad.telemetry.csv")
    with open(bad_csv, "w", encoding="utf-8") as f:
        f.write("t_s,power_w\n0.0,12\n0.2,12\n0.1,12\n")
    expect(raises(lambda: la.read_physical(bad_csv)), "telemetry with time going backwards is refused")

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
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "clock_offset"), "--mode", "qnx", "--warmup", "40"],
                       capture_output=True, text=True)
    expect(p.returncode == 2 and "refused" in p.stderr, "CLI: calibration on a damaged state refused", p.stdout + p.stderr)
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "clock_offset"), "--mode", "qnx", "--warmup", "40",
                        "--allow-unclean-calibration"], capture_output=True, text=True)
    expect(p.returncode == 0 and "[FORCED]" in p.stdout, "CLI: --allow-unclean-calibration forces it", p.stdout + p.stderr)
    p = subprocess.run([sys.executable, tool, os.path.join(ep, "normal"), "--mode", "qnx",
                        "--calibration", os.path.join(EVIDENCE, "gate", "n1"),
                        "--physical", os.path.join(WORK, "normal.power.csv"),
                        "--calibration-physical", os.path.join(WORK, "n1.telemetry.csv")], capture_output=True, text=True)
    expect(p.returncode == 0 and "physics: measured: power_w" in p.stdout and "INCIDENT 2.00" in p.stdout,
           "CLI: --physical makes physics measured and finds the power step", p.stdout + p.stderr)

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
