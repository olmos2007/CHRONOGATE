#!/usr/bin/env python3
"""Research program 3, synthetic scaffold: find a stamp offset between a camera and an IMU from motion,
and say when the data cannot determine it.

    p3_motion_offset.py [--episodes 40] [--seed 7] [--json FILE]

SYNTHETIC. No camera, no IMU, no image processing: the true rate w(t) is generated, the gyro reads it
with noise at 200 Hz, and the camera's image-motion signal is m(t_k) = s * w(t_k + d) + b + noise at 30 Hz, where d is the hidden stamp
offset of the camera (its driver stamps d late), s and b model an error of the spatial calibration. Real
work needs a hardware-synchronised recording and optical flow (PROPOSED, docs/research_programs.md).

Estimator. For every candidate offset c in [-60, 60] ms (0.5 ms grid) the gyro is interpolated at the
camera stamps shifted by c and correlated with m (Pearson: insensitive to s > 0 and b). The estimate is
the best c. A block bootstrap of the camera samples (blocks of 1 s, 100 resamples) gives a 95 % interval.
The estimator abstains (UNDETERMINED) when
  * the gyro carries too little change to correlate: std of dw/dt over the episode below MIN_EXCITATION, or
  * the interval is wider than MAX_WIDTH (the correlation peak is flat: e.g. a constant rotation rate).

Motion profiles: rich (several sinusoids and band-limited noise), weak (the same at 5 % amplitude),
constant (a constant rate plus sensor noise) and still (sensor noise only). Hidden offsets are uniform in
[-30, 30] ms, and 0 for a quarter of the episodes (the false-alarm check: a decided |estimate| > 5 ms
when the truth is 0)."""
import argparse
import json

import numpy as np

GYRO_HZ, CAM_HZ, DURATION_S = 200, 30, 60
GRID = np.arange(-60.0, 60.5, 0.5) * 1e-3
MIN_EXCITATION = 0.5      # rad/s^2, std of the gyro's derivative
MAX_WIDTH = 0.010         # s
GYRO_NOISE, CAM_NOISE = 0.01, 0.05
ALARM = 0.005


def motion(rng, profile):
    """True angular rate (what the camera sees) and the gyro's reading of it (plus sensor noise)."""
    t = np.arange(DURATION_S * GYRO_HZ) / GYRO_HZ
    if profile == "still":
        w = np.zeros_like(t)
    elif profile == "constant":
        w = np.full_like(t, 0.8)
    else:
        w = np.zeros_like(t)
        for _ in range(4):
            w += rng.uniform(0.2, 0.8) * np.sin(2 * np.pi * rng.uniform(0.2, 2.0) * t + rng.uniform(0, 2 * np.pi))
        w += 0.5 * np.convolve(rng.standard_normal(t.size), np.ones(20) / 20, mode="same")
        if profile == "weak":
            w *= 0.05
    return t, w, w + GYRO_NOISE * rng.standard_normal(t.size)


def camera(rng, t, w_true, d):
    tc = np.arange(0.2, DURATION_S - 0.2, 1 / CAM_HZ)
    s, b = rng.uniform(0.7, 1.3), rng.uniform(-0.1, 0.1)
    m = s * np.interp(tc + d, t, w_true) + b + CAM_NOISE * rng.standard_normal(tc.size)
    return tc, m


def corr_curve(X, y, idx):
    x = X[:, idx]
    y = y[idx]
    x = x - x.mean(axis=1, keepdims=True)
    y = y - y.mean()
    den = np.sqrt((x * x).sum(axis=1) * (y * y).sum()) + 1e-12
    return (x @ y) / den


def estimate(rng, t, w, tc, m):
    excitation = float(np.std(np.diff(w) * GYRO_HZ))
    # sensor noise alone gives std(dw/dt) of about sqrt(2) * GYRO_NOISE * GYRO_HZ; remove that part
    signal = max(0.0, excitation ** 2 - 2 * (GYRO_NOISE * GYRO_HZ) ** 2) ** 0.5
    X = np.interp(tc[None, :] + GRID[:, None], t, w)          # gyro at every shifted camera stamp
    best = float(GRID[np.argmax(corr_curve(X, m, np.arange(tc.size)))])
    out = {"estimate_s": best, "excitation": signal}
    if signal < MIN_EXCITATION:
        out["decision"] = "UNDETERMINED"
        out["why"] = "too little motion: excitation %.3f < %.1f rad/s^2" % (signal, MIN_EXCITATION)
        return out
    blk = CAM_HZ
    nb = tc.size // blk
    boots = []
    for _ in range(100):
        pick = rng.integers(0, nb, nb)
        idx = (pick[:, None] * blk + np.arange(blk)[None, :]).ravel()
        boots.append(GRID[np.argmax(corr_curve(X, m, idx))])
    lo, hi = np.percentile(boots, [2.5, 97.5])
    out["interval_s"] = [float(lo), float(hi)]
    if hi - lo > MAX_WIDTH:
        out["decision"] = "UNDETERMINED"
        out["why"] = "flat correlation: interval %.1f ms wide" % ((hi - lo) * 1e3)
    else:
        out["decision"] = "DECIDED"
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--episodes", type=int, default=40)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--json", default=None)
    a = ap.parse_args()
    rng = np.random.default_rng(a.seed)
    report = {"synthetic": True, "seed": a.seed, "episodes_per_profile": a.episodes, "profiles": {}}
    print("research program 3 (SYNTHETIC signals), %d episodes per profile, seed %d" % (a.episodes, a.seed))
    print("  profile    decided  undetermined  median |err|  max |err|  truth in interval  false alarms")
    for profile in ("rich", "weak", "constant", "still"):
        errs, inside, decided, und, fa, zero = [], 0, 0, 0, 0, 0
        for k in range(a.episodes):
            d = 0.0 if k % 4 == 0 else float(rng.uniform(-0.03, 0.03))
            t, w_true, w = motion(rng, profile)
            tc, m = camera(rng, t, w_true, d)
            r = estimate(rng, t, w, tc, m)
            if r["decision"] == "DECIDED":
                decided += 1
                errs.append(abs(r["estimate_s"] - d))
                inside += r["interval_s"][0] - 0.00025 <= d <= r["interval_s"][1] + 0.00025
                if d == 0.0:
                    zero += 1
                    fa += abs(r["estimate_s"]) > ALARM
            else:
                und += 1
        e = sorted(errs)
        row = {"decided": decided, "undetermined": und,
               "median_abs_error_ms": e[len(e) // 2] * 1e3 if e else None,
               "max_abs_error_ms": e[-1] * 1e3 if e else None,
               "truth_in_interval": (inside / decided) if decided else None,
               "false_alarms": fa, "decided_with_zero_offset": zero}
        report["profiles"][profile] = row
        print("  %-9s  %7d  %12d  %12s  %9s  %17s  %5d of %d" % (
            profile, decided, und,
            "%.2f ms" % row["median_abs_error_ms"] if e else "-",
            "%.2f ms" % row["max_abs_error_ms"] if e else "-",
            "%.0f %%" % (100 * row["truth_in_interval"]) if decided else "-", fa, zero))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(report, f, indent=1)
            f.write("\n")
    return report


if __name__ == "__main__":
    main()
