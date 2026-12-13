"""G1: sequential change detection on the monitor's age signal (CUSUM / EWMA vs baselines).

Question: can a statistical detector warn about a latency degradation long before the monitor's hard
rule (age > max_age) fires, and does it beat simple baselines at the SAME false-alarm rate?

Protocol (fixed seeds, separate calibration and test sets):
  * warm-up: the first 500 frames (5 s) give a robust reference (median, 1.4826 * MAD); z = (x - mu) / s;
  * thresholds of every tuned detector are set on 400 calibration traces without change so that 5 % of
    them raise an alarm in the remaining 25 s; the hard rule has no threshold to tune;
  * test: 400 fresh traces without change (held-out false-alarm rate) and 200 traces per change;
    the onset is uniform in frames [1000, 2000); an alarm before the onset is a false alarm;
  * a method is KEPT for a change only if it detects significantly more traces than the best baseline
    (exact McNemar test on paired traces, p < 0.01) or, at equal detection, has a lower median delay
    with a paired sign test p < 0.01."""
import math

import numpy as np

import g_data

WARMUP = 500
FA_TARGET = 0.05
CHANGES = [("step", 100_000), ("step", 200_000), ("ramp", 50_000), ("jitter", 1.5), ("jitter", 2.0)]


def zscore(x):
    ref = x[:WARMUP]
    ref = ref[~np.isnan(ref)]
    mu = np.median(ref)
    s = 1.4826 * np.median(np.abs(ref - mu))
    z = (x - mu) / s
    return np.nan_to_num(z[WARMUP:], nan=0.0)


def stat_static(z):
    return np.abs(z)


def stat_moving_average(z, w=50):
    c = np.cumsum(np.concatenate([[0.0], z]))
    out = np.zeros_like(z)
    for i in range(len(z)):
        lo = max(0, i + 1 - w)
        out[i] = abs((c[i + 1] - c[lo]) / (i + 1 - lo)) * math.sqrt(i + 1 - lo)
    return out


def stat_ewma(z, lam=0.05):
    out = np.empty_like(z)
    e = 0.0
    for i, v in enumerate(z):
        e = lam * v + (1 - lam) * e
        out[i] = abs(e)
    return out


def stat_cusum(z, k=0.25):
    out = np.empty_like(z)
    hi = lo = 0.0
    for i, v in enumerate(z):
        hi = max(0.0, hi + v - k)
        lo = max(0.0, lo - v - k)
        out[i] = max(hi, lo)
    return out


def stat_ewma_var(z, lam=0.05):
    out = np.empty_like(z)
    e = 1.0
    for i, v in enumerate(z):
        e = lam * v * v + (1 - lam) * e
        out[i] = e
    return out


def stat_cusum_var(z, r=1.5):
    # log-likelihood ratio of N(0, r^2) against N(0, 1)
    a, b = (1 - 1 / (r * r)) / 2, math.log(r)
    out = np.empty_like(z)
    s = 0.0
    for i, v in enumerate(z):
        s = max(0.0, s + a * v * v - b)
        out[i] = s
    return out


TUNED = {
    "static": stat_static,                 # baseline
    "moving_average": stat_moving_average, # baseline
    "ewma": stat_ewma,
    "cusum": stat_cusum,
    "ewma_var": stat_ewma_var,
    "cusum_var": stat_cusum_var,
}
BASELINES = ("hard_rule", "static", "moving_average")


def first_alarm(stat, h):
    idx = np.nonzero(stat > h)[0]
    return int(idx[0]) + WARMUP if len(idx) else None


def hard_rule_alarm(x):
    idx = np.nonzero(np.nan_to_num(x[WARMUP:], nan=0.0) > g_data.MAX_AGE_NS)[0]
    return int(idx[0]) + WARMUP if len(idx) else None


def mcnemar_p(b, c):
    """Exact two-sided McNemar p-value for b vs c discordant pairs."""
    n = b + c
    if n == 0:
        return 1.0
    k = min(b, c)
    p = sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n
    return min(1.0, 2 * p)


def run(sim, n_cal=400, n_none=400, n_change=200, seed=1000, noise="gaussian"):
    stats_cal = {m: [] for m in TUNED}
    for i in range(n_cal):
        _, x = g_data.trace(sim, seed + i, "none", 0, 0, noise)
        z = zscore(x)
        for m, f in TUNED.items():
            stats_cal[m].append(f(z).max())
    thr = {m: float(np.quantile(v, 1 - FA_TARGET)) for m, v in stats_cal.items()}

    def alarms(x):
        z = zscore(x)
        out = {"hard_rule": hard_rule_alarm(x)}
        for m, f in TUNED.items():
            out[m] = first_alarm(f(z), thr[m])
        return out

    methods = ["hard_rule"] + list(TUNED)
    fa = {m: 0 for m in methods}
    base = seed + 100_000
    for i in range(n_none):
        _, x = g_data.trace(sim, base + i, "none", 0, 0, noise)
        for m, a in alarms(x).items():
            fa[m] += a is not None
    result = {"noise": noise, "thresholds": thr, "false_alarm_rate": {m: fa[m] / n_none for m in methods}, "changes": {}}

    rng = np.random.default_rng(seed)
    for ci, (kind, mag) in enumerate(CHANGES):
        det = {m: np.zeros(n_change, bool) for m in methods}
        delay = {m: np.full(n_change, np.inf) for m in methods}
        for i in range(n_change):
            onset = int(rng.integers(1000, 2000))
            _, x = g_data.trace(sim, base + 10_000 * (ci + 1) + i, kind, onset, mag, noise)
            for m, a in alarms(x).items():
                if a is not None and a >= onset:
                    det[m][i] = True
                    delay[m][i] = (a - onset) / g_data.RATE_HZ
        best_base = max(BASELINES[1:], key=lambda m: det[m].sum())
        rows = {}
        for m in methods:
            b = int((det[m] & ~det[best_base]).sum())
            c = int((~det[m] & det[best_base]).sum())
            both = det[m] & det[best_base]
            faster = int((delay[m][both] < delay[best_base][both]).sum())
            slower = int((delay[m][both] > delay[best_base][both]).sum())
            p_det = mcnemar_p(b, c)
            p_delay = mcnemar_p(faster, slower)
            kept = m not in BASELINES and ((b > c and p_det < 0.01) or
                                           (b >= c and faster > slower and p_delay < 0.01))
            d = delay[m][det[m]]
            rows[m] = {"detected": float(det[m].mean()),
                       "median_delay_s": float(np.median(d)) if len(d) else None,
                       "vs_best_baseline": {"more": b, "fewer": c, "p": p_det,
                                            "faster": faster, "slower": slower, "p_delay": p_delay},
                       "kept": kept}
        result["changes"][f"{kind}:{mag}"] = {"best_baseline": best_base, "methods": rows}
    return result
