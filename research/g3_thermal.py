"""G3: RC thermal model for clock holdover against linear extrapolation.

Question: when a source loses its time reference (HOLDOVER in F1), can a thermal model of the crystal
predict the clock offset better than extrapolating the last measured rate?

Simulated truth (deliberately richer than the model):
  * load P(t) in [0, 1], piecewise constant, a new level every 20-120 s; the load is known (it is
    measured locally);
  * temperature is TWO-pole: T = Ta + g1 * (P filtered with tau1 in [20, 60] s) + g2 * (P filtered
    with tau2 in [200, 600] s), g1 in [5, 15] C, g2 in [5, 15] C, plus 0.05 C sensor-free noise;
  * crystal frequency error (ppm) = f0 + beta * (T - T0)^2, f0 in [-5, 5], beta in [-0.04, -0.03]
    ppm/C^2, turnover T0 in [20, 30] C;
  * offset measurements every second during 900 s of calibration, noise sigma 20 us; then 300 s of
    holdover without measurements.
Predictors of the holdover offset:
  * last_rate_60 / last_rate_300: linear fit of the last 60 s or 300 s, extrapolated (baselines; this
    is what a constant-drift calibration does);
  * rc1: ONE-pole model, tau on a log grid [5, 2000] s, temperature proxy u = P filtered with tau, rate
    = c0 + c1 u + c2 u^2, offset fitted by linear least squares for each tau; the best tau by residual.
Metric over 200 seeds: maximum absolute offset error over the holdover. rc1 is KEPT if its error is
lower than the better baseline in significantly more seeds (sign test, p < 0.01) and its median error
is lower. Note: this is an estimate, not a bound; F1's guaranteed interval is not replaced."""
import math

import numpy as np

DT = 1.0
CAL_S = 900
HOLD_S = 300


def lowpass(p, tau):
    a = math.exp(-DT / tau)
    out = np.empty_like(p)
    y = p[0]
    for i, v in enumerate(p):
        y = a * y + (1 - a) * v
        out[i] = y
    return out


def scenario(rng):
    n = CAL_S + HOLD_S
    p = np.empty(n)
    i = 0
    while i < n:
        d = int(rng.integers(20, 121))
        p[i:i + d] = rng.uniform(0, 1)
        i += d
    t1, t2 = rng.uniform(20, 60), rng.uniform(200, 600)
    g1, g2 = rng.uniform(5, 15), rng.uniform(5, 15)
    temp = 25 + g1 * lowpass(p, t1) + g2 * lowpass(p, t2) + 0.05 * rng.standard_normal(n)
    f0, beta, t0 = rng.uniform(-5, 5), rng.uniform(-0.04, -0.03), rng.uniform(20, 30)
    ppm = f0 + beta * (temp - t0) ** 2
    offset_us = np.cumsum(ppm * DT)              # 1 ppm for 1 s = 1 us
    meas = offset_us[:CAL_S] + 20 * rng.standard_normal(CAL_S)
    return p, offset_us, meas


def linear_extrapolate(meas, span):
    t = np.arange(CAL_S - span, CAL_S, dtype=float)
    a, b = np.polyfit(t, meas[CAL_S - span:], 1)
    th = np.arange(CAL_S, CAL_S + HOLD_S, dtype=float)
    return a * th + b


def rc1(p, meas):
    best = None
    t = np.arange(CAL_S + HOLD_S, dtype=float)
    for tau in np.geomspace(5, 2000, 40):
        u = lowpass(p, tau)
        cols = np.stack([np.ones_like(u), u, u * u])
        integ = np.cumsum(cols * DT, axis=1)                 # offset = o0 + sum(rate)
        A = np.column_stack([np.ones(CAL_S), integ[:, :CAL_S].T])
        coef, *_ = np.linalg.lstsq(A, meas, rcond=None)
        res = float(np.sum((A @ coef - meas) ** 2))
        if best is None or res < best[0]:
            Ah = np.column_stack([np.ones(HOLD_S), integ[:, CAL_S:].T])
            best = (res, Ah @ coef, float(tau))
    return best[1], best[2]


def sign_p(b, c):
    n = b + c
    if n == 0:
        return 1.0
    k = min(b, c)
    return min(1.0, 2 * sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n)


def run(n=200, seed=3000):
    errs = {"last_rate_60": [], "last_rate_300": [], "rc1": []}
    for i in range(n):
        rng = np.random.default_rng(seed + i)
        p, truth, meas = scenario(rng)
        th = truth[CAL_S:]
        errs["last_rate_60"].append(np.abs(linear_extrapolate(meas, 60) - th).max())
        errs["last_rate_300"].append(np.abs(linear_extrapolate(meas, 300) - th).max())
        pred, _ = rc1(p, meas)
        errs["rc1"].append(np.abs(pred - th).max())
    e = {k: np.array(v) for k, v in errs.items()}
    best = min(("last_rate_60", "last_rate_300"), key=lambda k: np.median(e[k]))
    wins = int((e["rc1"] < e[best]).sum())
    losses = int((e["rc1"] > e[best]).sum())
    p = sign_p(wins, losses)
    return {"max_error_us": {k: {"median": float(np.median(v)), "p95": float(np.quantile(v, 0.95))}
                             for k, v in e.items()},
            "best_baseline": best, "rc1_wins": wins, "rc1_losses": losses, "p": p,
            "kept": bool(wins > losses and p < 0.01 and np.median(e["rc1"]) < np.median(e[best]))}
