#!/usr/bin/env python3
"""Research program 2, host scaffold: how long after the reference is lost can measurements still be aligned?

    p2_holdover_metrics.py CALIB_DRIVER WORK [--seeds 30] [--threshold-ms 10] [--json FILE]

SYNTHETIC: traces from research/g3_thermal.py physics (tools/holdover_forecast.py --make-synthetic), not a
measured crystal. The guaranteed interval is F1 (core/cg_calib.c) over the last 60 s before the loss,
widened by the declared drift (100 ppm) during holdover.

The review asks for two metrics together, because the first alone rewards useless wide intervals:
  coverage    the share of holdover points whose true time lies inside the declared interval;
  usefulness  the share whose half-width is at most THRESHOLD (default 10 ms = half of max_skew 20 ms
              of the demonstration group): narrow enough for the working rule.
The answer to the practical question is the usable holdover: the longest holdover for which both hold.

PROPOSED (docs/research_programs.md): a hardware reference pulse (PPS), induced drift and reference
loss on a real target; connecting the calibration module to the monitor's main path; restart and
recovery of synchronisation."""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import holdover_forecast as hf  # noqa: E402

CHECKPOINTS_S = [0, 10, 30, 60, 90, 120, 180, 300]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("driver")
    ap.add_argument("work")
    ap.add_argument("--seeds", type=int, default=30)
    ap.add_argument("--threshold-ms", type=float, default=10.0)
    ap.add_argument("--window-s", type=float, default=60.0, help="F1 window before the loss (default 60 s)")
    ap.add_argument("--json", default=None)
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    thr = a.threshold_ms * 1e6
    per = {c: {"n": 0, "covered": 0, "useful": 0, "half_width_ns": []} for c in CHECKPOINTS_S}
    usable = []
    miss_log = []
    refused = []
    for seed in range(5000, 5000 + a.seeds):
        path = os.path.join(a.work, "trace%d.csv" % seed)
        hf.make_synthetic(seed, path)
        body = path + ".body"
        with open(path) as f:
            f.readline()                      # the SYNTHETIC comment line
            open(body, "w").write(f.read())
        r = hf.analyse(hf.load_trace(body), a.driver, window_s=a.window_s)
        if "error" in r:
            refused.append({"seed": seed, "f1_window": r["f1_window"]})   # F1 saw the model break: no interval
            continue
        misses = [p for p in r["points"] if not p["truth_inside_guarantee"]]
        if misses:
            m = misses[0]
            lo, hi = m["guaranteed_ns"]
            miss_log.append({"seed": seed, "points_outside": len(misses), "first_at_s": m["holdover_s"],
                             "outside_by_ns": (lo - m["true_ns"]) if m["true_ns"] < lo else (m["true_ns"] - hi)})
        last_ok = 0.0
        for p in r["points"]:
            ok = p["truth_inside_guarantee"] and p["half_width_ns"] <= thr
            if ok:
                last_ok = p["holdover_s"]
            else:
                break
        usable.append(last_ok)
        for p in r["points"]:
            c = round(p["holdover_s"])
            if c in per and abs(p["holdover_s"] - c) < 0.5:
                e = per[c]
                e["n"] += 1
                e["covered"] += p["truth_inside_guarantee"]
                e["useful"] += p["half_width_ns"] <= thr
                e["half_width_ns"].append(p["half_width_ns"])
    rows = []
    for c in CHECKPOINTS_S:
        e = per[c]
        if not e["n"]:
            continue
        hw = sorted(e["half_width_ns"])
        rows.append({"holdover_s": c, "traces": e["n"], "coverage": e["covered"] / e["n"],
                     "usefulness": e["useful"] / e["n"], "median_half_width_ms": hw[len(hw) // 2] / 1e6})
    usable.sort()
    report = {"synthetic": True, "threshold_ms": a.threshold_ms, "window_s": a.window_s, "seeds": a.seeds, "checkpoints": rows,
              "truth_outside": miss_log, "f1_refused": refused, "usable_holdover_s": {"min": usable[0], "median": usable[len(usable) // 2], "max": usable[-1]}}
    print("research program 2 (host scaffold, SYNTHETIC traces), F1 window %.0f s, threshold %.1f ms"
          % (a.window_s, a.threshold_ms))
    print("  holdover   coverage   usefulness   median half-width")
    for r in rows:
        print("  %6d s   %7.1f %%   %8.1f %%   %9.3f ms" % (r["holdover_s"], 100 * r["coverage"],
                                                          100 * r["usefulness"], r["median_half_width_ms"]))
    u = report["usable_holdover_s"]
    print("  usable holdover (truth inside and half-width <= threshold): min %.0f s, median %.0f s, max %.0f s"
          % (u["min"], u["median"], u["max"]))
    if refused:
        print("  F1 gave no interval (model broken inside the window) on %d of %d traces" % (len(refused), a.seeds))
    for m in miss_log:
        print("  seed %d: truth outside the interval at %d points, first at %.0f s, by %d ns"
              % (m["seed"], m["points_outside"], m["first_at_s"], m["outside_by_ns"]))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(report, f, indent=1)
            f.write("\n")
    return report


if __name__ == "__main__":
    main()
