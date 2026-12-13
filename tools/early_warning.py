#!/usr/bin/env python3
"""Early warning on latency degradation (stage G1 integrated, experimental, offline).

    early_warning.py RUN --calibration NORMAL_RUN --mode host|qnx [--fa-per-hour R] [--json FILE]

Two CUSUM detectors per source on the monitor's own age_ns of accepted frames: one on the mean
(two-sided, k = 0.25 in robust z units) and one on the spread (log-likelihood ratio of sigma x 1.5).
Research G1 (research/RESULTS.md) found this pair the only one never clearly worse than simple
baselines and clearly better with scheduler spikes.

Calibration comes from a separate NORMAL run of the same configuration (verified like RUN): per
source the robust centre and scale (median, 1.4826 x MAD) of age_ns, and the alarm thresholds. The
thresholds are set by block bootstrap of the calibration residuals (blocks of 50 frames; research G5
found block bootstrap the most faithful generator of these traces): 400 change-free series of RUN's
length, threshold = the (1 - alpha) quantile of their maximum statistic, alpha = fa_per_hour x RUN's
duration in hours (at most 0.5), split between the two detectors; never below the Lorden bound
ln(2n / alpha) in log-likelihood units, which holds for Gaussian noise whatever the calibration sample
gives (a bounded jitter otherwise yields thresholds that noise exceeds). This is a statistical warning with a stated false-alarm budget, not a
proof: the contract verdicts of the windows are untouched, and a warning says nothing about them.

Each alarm gives: the source, the detector (mean up / mean down / spread up), the arrival time, the
segment (from the last time the statistic was zero, i.e. the estimated start, to the alarm), the
age statistics before and inside the segment, and the calibration used (run, receipt, centre,
scale, thresholds, alpha)."""
import argparse
import json
import math
import os
import sys
from collections import defaultdict

import random

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402

K_MEAN = 0.25
SIGMA_RATIO = 1.5
BLOCK = 50
BOOT = 400
MIN_FRAMES = 200


def source_signature(run):
    """The calibration must come from the same sources: name, clock domain and declared rate."""
    return {sid: (s.get("name"), s.get("domain"), s.get("rate_hz")) for sid, s in run["config"][0].items()}


def ages(run):
    out = defaultdict(list)
    for e in run["events"]:
        if e["event_type"] == "ACCEPT" and e["age_ns"] is not None:
            out[e["source_id"]].append((e["arrival_ns"], e["sequence"], e["age_ns"]))
    return out


def robust(xs):
    s = sorted(xs)
    med = s[len(s) // 2] if len(s) % 2 else (s[len(s) // 2 - 1] + s[len(s) // 2]) / 2
    dev = sorted(abs(x - med) for x in xs)
    mad = dev[len(dev) // 2]
    return med, max(1.4826 * mad, 1.0)


def run_cusum(z):
    """Yields (index, mean_hi, mean_lo, spread, start_hi, start_lo, start_sp)."""
    a, b = (1 - 1 / SIGMA_RATIO ** 2) / 2, math.log(SIGMA_RATIO)
    hi = lo = sp = 0.0
    shi = slo = ssp = 0
    for i, v in enumerate(z):
        hi = max(0.0, hi + v - K_MEAN)
        lo = max(0.0, lo - v - K_MEAN)
        sp = max(0.0, sp + a * v * v - b)
        if hi == 0.0:
            shi = i + 1
        if lo == 0.0:
            slo = i + 1
        if sp == 0.0:
            ssp = i + 1
        yield i, hi, lo, sp, shi, slo, ssp


def max_stats(z):
    m_mean = m_sp = 0.0
    for _, hi, lo, sp, *_ in run_cusum(z):
        m_mean = max(m_mean, hi, lo)
        m_sp = max(m_sp, sp)
    return m_mean, m_sp


def calibrate(cal_ages, n_target, alpha, seed):
    med, scale = robust(cal_ages)
    z = [(x - med) / scale for x in cal_ages]
    rng = random.Random(seed)
    blocks = [z[i:i + BLOCK] for i in range(0, len(z) - BLOCK + 1)]
    means, sps = [], []
    for _ in range(BOOT):
        series = []
        while len(series) < n_target:
            series.extend(blocks[rng.randrange(len(blocks))])
        m, s = max_stats(series[:n_target])
        means.append(m)
        sps.append(s)
    q = lambda v: sorted(v)[min(len(v) - 1, int(math.ceil((1 - alpha / 2) * len(v))) - 1)]  # noqa: E731
    # alpha is split between the two detectors (Bonferroni). Floor: for a CUSUM of log-likelihood ratios,
    # P(any alarm in n frames) <= n * exp(-h) (Lorden), so h = ln(2n / alpha) keeps the budget whenever the
    # Gaussian model holds; the bootstrap quantile raises it for heavier tails. Without the floor, a bounded
    # (e.g. uniform) jitter gives tiny bootstrap thresholds that a slightly shifted centre already exceeds.
    floor = math.log(2 * n_target / alpha)
    return {"centre_ns": med, "scale_ns": scale,
            "h_mean": max(q(means), 2 * floor),          # the mean statistic is 2x its log-likelihood ratio
            "h_spread": max(q(sps), floor), "h_floor_llr": floor}


def detect(series, cal):
    z = [(x[2] - cal["centre_ns"]) / cal["scale_ns"] for x in series]
    alarms = []
    fired = set()
    for i, hi, lo, sp, shi, slo, ssp in run_cusum(z):
        for kind, stat, start, h in (("mean up", hi, shi, cal["h_mean"]), ("mean down", lo, slo, cal["h_mean"]),
                                     ("spread up", sp, ssp, cal["h_spread"])):
            if kind not in fired and stat > h:
                fired.add(kind)
                alarms.append((kind, i, min(start, i)))
    return alarms


def describe(x):
    if not x:
        return None
    s = sorted(x)
    return {"n": len(s), "median_ns": s[len(s) // 2], "p95_ns": s[min(len(s) - 1, int(0.95 * len(s)))]}


def analyse(run, cal_run, fa_per_hour=1.0, seed=1):
    sources = run["config"][0]
    tgt, cal = ages(run), ages(cal_run)
    t0 = min((s[0][0] for s in tgt.values() if s), default=0)
    t1 = max((s[-1][0] for s in tgt.values() if s), default=0)
    hours = max(t1 - t0, 1) / 3.6e12
    alpha = min(0.5, fa_per_hour * hours)
    out = {"schema": "chronogate.early_warning/1", "experimental": True,
           "note": ("Statistical warning on the monitor's age_ns, calibrated on a normal run; false-alarm budget "
                    f"{fa_per_hour:g} per hour (alpha {alpha:.3g} for this run). Window verdicts are unaffected."),
           "run": run["receipt"]["run_id"], "receipt_sha256": run["receipt"]["sha256"],
           "calibration_run": cal_run["receipt"]["run_id"], "calibration_receipt_sha256": cal_run["receipt"]["sha256"],
           "fa_per_hour": fa_per_hour, "alpha": alpha, "sources": {}, "alarms": []}
    for sid, series in sorted(tgt.items()):
        name = sources.get(sid, {}).get("name", f"source {sid}")
        if len(series) < MIN_FRAMES or len(cal.get(sid, [])) < MIN_FRAMES:
            out["sources"][name] = {"status": "NOT_ASSESSED", "why": f"fewer than {MIN_FRAMES} accepted frames"}
            continue
        c = calibrate([x[2] for x in cal[sid]], len(series), alpha, seed + sid)
        out["sources"][name] = {"status": "ASSESSED", "frames": len(series), **{k: round(v, 3) for k, v in c.items()}}
        for kind, i, start in detect(series, c):
            before = [x[2] for x in series[:start]]
            inside = [x[2] for x in series[start:i + 1]]
            out["alarms"].append({
                "source": name, "kind": kind, "alarm_s": (series[i][0] - t0) / 1e9,
                "alarm_sequence": series[i][1], "start_s": (series[start][0] - t0) / 1e9,
                "segment": f"seq {series[start][1]}..{series[i][1]} ({i - start + 1} frames)",
                "age_before": describe(before), "age_in_segment": describe(inside),
                "calibration": f"{cal_run['receipt']['run_id']}: centre {c['centre_ns']:.0f} ns, scale {c['scale_ns']:.0f} ns, "
                               f"h {c['h_mean' if kind.startswith('mean') else 'h_spread']:.2f}"})
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--calibration", required=True)
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--fa-per-hour", type=float, default=1.0)
    ap.add_argument("--json")
    a = ap.parse_args()
    try:
        run, cal = ar.load_run(a.run_dir, a.mode), ar.load_run(a.calibration, a.mode)
    except ar.StrictError as exc:
        print(f"early_warning: REJECTED: {exc}", file=sys.stderr)
        return 2
    if source_signature(run) != source_signature(cal):
        print("early_warning: REJECTED: the calibration run has other sources", file=sys.stderr)
        return 2
    res = analyse(run, cal, a.fa_per_hour)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
    print(res["note"])
    for name, s in res["sources"].items():
        print(f"  {name}: {s['status']}")
    for al in res["alarms"]:
        print(f"  ALARM {al['source']} {al['kind']} at {al['alarm_s']:.2f} s, {al['segment']}; "
              f"median age {al['age_before']['median_ns'] if al['age_before'] else '-'} -> {al['age_in_segment']['median_ns']} ns")
    if not res["alarms"]:
        print("  no alarm")
    return 0


if __name__ == "__main__":
    sys.exit(main())
