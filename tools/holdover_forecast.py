#!/usr/bin/env python3
"""Holdover: guaranteed interval (F1) and an experimental RC thermal forecast beside it (stage G3).

    holdover_forecast.py TRACE.csv --driver CALIB_DRIVER [--nominal-ns 1000] [--lat-min-ns N --lat-max-ns N]
                         [--max-drift-ppm P] [--window-s 30] [--json FILE]
    holdover_forecast.py --make-synthetic SEED -o TRACE.csv     (SYNTHETIC trace, research G3 physics)

TRACE.csv columns: raw (source counter), arrival_ns (monitor arrival; empty once the reference is
lost), load (0..1, measured locally, every row), true_ns (optional; only synthetic traces have it).

Guaranteed interval. The last window_s seconds of samples before the loss go through the F1 module
(core/cg_calib.c via its trace driver): it returns the interval of the true time of the last raw
stamp, valid if the declared latency bounds hold and the clock is linear within that window (default
30 s: with 60 s the thermal curvature of the synthetic crystal put the truth up to 47 us outside on 4 of
200 traces; research program 2, research/programs/p2_holdover_metrics.py). During
holdover, every later raw stamp is bounded by the declared drift alone:
    lo = lo_last + d * nominal * (1 - ppm), hi = hi_last + d * nominal * (1 + ppm), d = raw - raw_last.
Over the whole run F1 is NOT applied: a crystal whose rate follows temperature breaks the linear model
over minutes, and F1 then reports INVALID (shown in the output) instead of a wrong interval.

Experimental forecast. A one-pole RC temperature proxy u = load filtered with tau, clock error rate
c0 + c1 u + c2 u^2, fitted by least squares on the window's midpoint offsets (tau on a log grid), then
integrated over the holdover and anchored at the middle of F1's interval at the last sample (the model
predicts the change during holdover, not the level). It is a point estimate with no bound; it never narrows the guaranteed
interval. If it falls outside, the output says FORECAST_OUTSIDE_GUARANTEE: the model contradicts the
declared bounds. The research result (research/RESULTS.md, G3) is from simulation only."""
import argparse
import csv
import json
import math
import os
import subprocess
import sys

import numpy as np


def load_trace(path):
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows.append({"raw": int(r["raw"]), "arrival_ns": int(r["arrival_ns"]) if r.get("arrival_ns") else None,
                         "load": float(r["load"]), "true_ns": int(r["true_ns"]) if r.get("true_ns") else None})
    return rows


def lowpass(p, tau, dt):
    a = math.exp(-dt / tau)
    out = np.empty(len(p))
    y = p[0]
    for i, v in enumerate(p):
        y = a * y + (1 - a) * v
        out[i] = y
    return out


def f1(driver, samples, nominal, lat_min, lat_max, ppm, full=False):
    lines = [f"P {nominal} 1 {lat_min} {lat_max} {ppm} 1000000000 {10**12} {10**15}"]
    lines += [f"A {s['raw']} {s['arrival_ns']}" for s in samples]
    lines.append(f"M {samples[-1]['raw']}")
    out = subprocess.run([driver], input="\n".join(lines) + "\n", capture_output=True, text=True, check=True).stdout.split()
    statuses = [out[i + 1] for i in range(len(out) - 1) if out[i] == "A"]
    m = out[out.index("M") + 1:]
    interval = None if m[0] == "-" else (int(m[0]), int(m[1]))
    return statuses[-1], interval


def rc_forecast(rows, sync_idx, nominal, lat_mid, dt):
    """Offsets y = (arrival - lat_mid) - raw * nominal over the sync rows; forecast for every row."""
    raw = np.array([r["raw"] for r in rows], dtype=float)
    load = np.array([r["load"] for r in rows])
    y = np.array([rows[i]["arrival_ns"] - lat_mid - raw[i] * nominal for i in sync_idx])
    best = None
    for tau in np.geomspace(5, 2000, 40):
        u = lowpass(load, tau, dt)
        cols = np.stack([np.ones_like(u), u, u * u]) * dt * 1e3       # ppm * s -> ns
        integ = np.cumsum(cols, axis=1)
        A = np.column_stack([np.ones(len(sync_idx)), integ[:, sync_idx].T])
        coef, *_ = np.linalg.lstsq(A, y, rcond=None)
        res = float(np.sum((A @ coef - y) ** 2))
        if best is None or res < best[0]:
            best = (res, coef, tau, integ)
    _, coef, tau, integ = best
    pred = coef[0] + coef[1:] @ integ
    return raw * nominal + pred, float(tau)


def analyse(rows, driver, nominal=1000, lat_min=1_000_000, lat_max=3_000_000, ppm=100, window_s=30, dt=1.0):
    sync = [i for i, r in enumerate(rows) if r["arrival_ns"] is not None]
    last = sync[-1]
    win = [i for i in sync if rows[i]["raw"] >= rows[last]["raw"] - window_s * 1e9 / nominal]
    whole_status, _ = f1(driver, [rows[i] for i in sync], nominal, lat_min, lat_max, ppm)
    status, iv = f1(driver, [rows[i] for i in win], nominal, lat_min, lat_max, ppm)
    out = {"schema": "chronogate.holdover/1", "f1_whole_history": whole_status, "f1_window": status,
           "window_s": window_s, "declared": {"nominal_ns_per_tick": nominal, "lat_min_ns": lat_min,
                                              "lat_max_ns": lat_max, "max_drift_ppm": ppm},
           "experimental_forecast": "RC one-pole thermal model; point estimate, no bound, never narrows the interval",
           "points": []}
    if iv is None:
        out["error"] = "F1 gives no interval for the window"
        return out
    forecast, tau = rc_forecast(rows, sync, nominal, (lat_min + lat_max) / 2, dt)
    # baseline of research G3: the last 60 s rate, extrapolated (independent of the F1 window)
    base = [i for i in sync if rows[i]["raw"] >= rows[last]["raw"] - 60 * 1e9 / nominal]
    tx = np.array([rows[i]["raw"] * nominal for i in base], dtype=float)
    ty = np.array([rows[i]["arrival_ns"] - (lat_min + lat_max) / 2 for i in base], dtype=float)
    a, b = np.polyfit(tx - tx[0], ty, 1)
    out["rc_tau_s"] = tau
    # the model predicts how the error evolves; its level is anchored at the middle of F1's interval at the
    # last sample (the best-known value), so only the change during holdover comes from the model
    forecast = forecast + ((iv[0] + iv[1]) / 2 - forecast[last])
    for i in range(last, len(rows)):
        d = rows[i]["raw"] - rows[last]["raw"]
        lo = iv[0] + d * nominal * (1 - ppm * 1e-6)
        hi = iv[1] + d * nominal * (1 + ppm * 1e-6)
        f = float(forecast[i])
        pt = {"holdover_s": d * nominal / 1e9, "guaranteed_ns": [math.floor(lo), math.ceil(hi)],
              "half_width_ns": (hi - lo) / 2, "forecast_ns": round(f), "linear_ns": round(a * (rows[i]["raw"] * nominal - tx[0]) + b),
              "forecast_inside_guarantee": lo <= f <= hi}
        if rows[i]["true_ns"] is not None:
            t = rows[i]["true_ns"]
            pt.update(true_ns=t, truth_inside_guarantee=lo <= t <= hi, forecast_error_ns=abs(f - t),
                      linear_error_ns=abs(pt["linear_ns"] - t))
        out["points"].append(pt)
    out["status"] = ("FORECAST_OUTSIDE_GUARANTEE" if not all(p["forecast_inside_guarantee"] for p in out["points"])
                     else "OK")
    return out


def make_synthetic(seed, path):
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "research"))
    import g3_thermal as g
    rng = np.random.default_rng(seed)
    p, offset_us, _ = g.scenario(rng)
    n = len(p)
    t_ns = (np.arange(n) * 1e9).astype(np.int64) + 10 ** 12
    raw = ((t_ns - 10 ** 12) / 1000 + offset_us).astype(np.int64) + 10 ** 9   # 1 us nominal ticks, clock error offset_us
    lat = rng.uniform(1e6, 3e6, n)
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        f.write("# SYNTHETIC: research/g3_thermal.py physics (two-pole thermal, quadratic crystal), not a measurement\n")
        w.writerow(["raw", "arrival_ns", "load", "true_ns"])
        for i in range(n):
            arr = int(t_ns[i] + lat[i]) if i < g.CAL_S else ""
            w.writerow([int(raw[i]), arr, f"{p[i]:.6f}", int(t_ns[i])])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("trace", nargs="?")
    ap.add_argument("--driver")
    ap.add_argument("--nominal-ns", type=int, default=1000)
    ap.add_argument("--lat-min-ns", type=int, default=1_000_000)
    ap.add_argument("--lat-max-ns", type=int, default=3_000_000)
    ap.add_argument("--max-drift-ppm", type=int, default=100)
    ap.add_argument("--window-s", type=float, default=30)
    ap.add_argument("--json")
    ap.add_argument("--make-synthetic", type=int)
    ap.add_argument("-o")
    a = ap.parse_args()
    if a.make_synthetic is not None:
        make_synthetic(a.make_synthetic, a.o)
        return 0
    rows = load_trace(a.trace) if not open(a.trace).readline().startswith("#") else None
    if rows is None:
        with open(a.trace) as f:
            f.readline()
            tmp = a.trace + ".body"
            open(tmp, "w").write(f.read())
        rows = load_trace(tmp)
        os.remove(tmp)
    res = analyse(rows, a.driver, a.nominal_ns, a.lat_min_ns, a.lat_max_ns, a.max_drift_ppm, a.window_s)
    if a.json:
        json.dump(res, open(a.json, "w"), indent=1)
    print(f"F1 over the whole history: {res['f1_whole_history']}; over the last {a.window_s:g} s: {res['f1_window']}")
    for p in res["points"][::60] + res["points"][-1:]:
        line = (f"  holdover {p['holdover_s']:7.1f} s: guaranteed ±{p['half_width_ns'] / 1e6:.3f} ms, "
                f"forecast {'inside' if p['forecast_inside_guarantee'] else 'OUTSIDE'}")
        if "forecast_error_ns" in p:
            line += (f"; truth {'inside' if p['truth_inside_guarantee'] else 'OUTSIDE'}, forecast error "
                     f"{p['forecast_error_ns'] / 1e3:.1f} us, linear error {p['linear_error_ns'] / 1e3:.1f} us")
        print(line)
    print("status:", res.get("status", res.get("error")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
