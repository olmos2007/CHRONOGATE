#!/usr/bin/env python3
"""Holdover (G3 beside F1) on 34 SYNTHETIC thermal traces: the guaranteed interval always holds the
truth, the experimental forecast never leaves it, and the forecast beats linear extrapolation in the
median of the maximum error. Also records how often F1 over the whole history reports INVALID (a
thermally wandering crystal breaks its linear model) - the reason the window is used.

    test_holdover.py CALIB_DRIVER WORK"""
import os
import statistics
import sys

DRIVER, WORK = sys.argv[1:3]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import holdover_forecast as hf  # noqa: E402

os.makedirs(WORK, exist_ok=True)
failures = 0


def expect(cond, what):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    failures += not cond


inside = total = outside_fc = invalid_whole = 0
fc_err, lin_err = [], []
# 3100..3129: the original set; 5025, 5039, 5056, 5141: traces on which a 60 s F1 window put the truth
# outside the interval (thermal curvature inside the window), the regression for the 30 s default
SEEDS = list(range(3100, 3130)) + [5025, 5039, 5056, 5141]
for seed in SEEDS:
    path = os.path.join(WORK, f"trace{seed}.csv")
    hf.make_synthetic(seed, path)
    with open(path) as f:
        f.readline()
        body = path + ".body"
        open(body, "w").write(f.read())
    r = hf.analyse(hf.load_trace(body), DRIVER)
    invalid_whole += r["f1_whole_history"] == "INVALID"
    pts = r["points"]
    total += len(pts)
    inside += sum(p["truth_inside_guarantee"] for p in pts)
    outside_fc += sum(not p["forecast_inside_guarantee"] for p in pts)
    fc_err.append(max(p["forecast_error_ns"] for p in pts))
    lin_err.append(max(p["linear_error_ns"] for p in pts))
expect(inside == total, f"truth inside the guaranteed interval at {inside} of {total} holdover points")
expect(outside_fc == 0, "the forecast never leaves the guaranteed interval")
mf, ml = statistics.median(fc_err), statistics.median(lin_err)
expect(mf < ml, f"median of the max error over 300 s: forecast {mf / 1e3:.0f} us, linear {ml / 1e3:.0f} us")
print(f"info F1 over the whole 900 s history reports INVALID on {invalid_whole} of {len(SEEDS)} traces (linear model broken)")
sys.exit(1 if failures else 0)
