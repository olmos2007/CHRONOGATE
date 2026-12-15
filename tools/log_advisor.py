#!/usr/bin/env python3
"""Offline log advisor: an adaptive state model over seven run-level quantities (experimental).

    log_advisor.py RUN --mode host|qnx [--calibration NORMAL_RUN] [--bin DURATION] [--warmup N]
                   [--regime-after N] [--goal NAME=VALUE ...] [--json OUT]

The run is read once through analyze_run.load_run (sizes and SHA-256 against the manifest). Its
time axis is cut into bins (default: the longest reference period of any group, so about one window
per group per bin) and each bin gives seven quantities, the "seven foundations":

    physics      monitor core CPU time per received frame (us)          Физика (энергия)
    time         median skew of the windows closed in the bin (ms)      Время (шаг)
    signal       accepted frames per second                             Сигнал (поток)
    technology   accepted / offered frames over all batch attempts      Технология (КПД)
    algorithm    share of closed windows with a decided verdict         Алгоритм (сходимость)
    environment  largest frame age as a share of its source's max_age   Среда (поле)
    process      median verdict latency: window close - reference time  Процесс (отклик)

A quantity with nothing to measure in a bin (no window closed, no batch) is missing, not zero.

AdaptiveCore is a recursive least-squares state model z_t = A [z_{t-1}; 1] + e_t with a forgetting
factor, over the quantities normalised by a robust centre and scale. The squared Mahalanobis
distance of each innovation (over the observed quantities only) is compared with chi-square
quantiles. A step above the gate (chi-square p = 0.001 by default) does not update A or the
innovation covariance S, and the next prediction starts from the model's own prediction instead of
the outlier, so a short fault is not learned and the return to normal is not flagged. A run of
--regime-after gated steps is accepted as a new regime: the parameter covariance P is reset and the
model relearns. ExplainableAdvisor holds the explicit goals and turns the core's output into a
verdict with reasons; it never changes the core.

Calibration: --calibration takes a normal run of the same configuration (same sources); its bins
give the robust centre and scale, an initial A by ridge regression, and S from its residuals. Without
it the first --warmup bins of the run itself are used, which is weaker and is said in the output.

This is a statistical advisor, not a proof. Window verdicts are unaffected, the arbiter never reads
this output, and a statement here says nothing about a window's PASS, FAIL or INDETERMINATE."""
import argparse
import bisect
import json
import math
import os
import sys
from collections import Counter
from dataclasses import dataclass, field

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402

SCHEMA = "chronogate.log_advisor/1"


# --------------------------------------------------------------------------------------------- math

def _gammainc_lower(a, x):
    """Regularised lower incomplete gamma P(a, x): series below a + 1, continued fraction above."""
    if x <= 0.0:
        return 0.0
    log_front = -x + a * math.log(x) - math.lgamma(a)
    if x < a + 1.0:
        term = total = 1.0 / a
        n = a
        for _ in range(1000):
            n += 1.0
            term *= x / n
            total += term
            if abs(term) < abs(total) * 1e-16:
                break
        return min(1.0, total * math.exp(log_front))
    tiny = 1e-300
    b = x + 1.0 - a
    c, d = 1.0 / tiny, 1.0 / b
    h = d
    for i in range(1, 1000):
        an = -i * (i - a)
        b += 2.0
        d = an * d + b
        d = tiny if abs(d) < tiny else d
        c = b + an / c
        c = tiny if abs(c) < tiny else c
        d = 1.0 / d
        delta = d * c
        h *= delta
        if abs(delta - 1.0) < 1e-16:
            break
    return max(0.0, 1.0 - math.exp(log_front) * h)


def chi2_cdf(x, dof):
    return _gammainc_lower(dof / 2.0, x / 2.0)


_PPF_CACHE = {}


def chi2_ppf(q, dof):
    """Quantile of the chi-square distribution by bisection on the CDF (no scipy needed)."""
    if not 0.0 < q < 1.0 or dof < 1:
        raise ValueError("chi2_ppf needs 0 < q < 1 and dof >= 1")
    key = (q, dof)
    if key not in _PPF_CACHE:
        lo, hi = 0.0, max(1.0, 2.0 * dof)
        while chi2_cdf(hi, dof) < q:
            hi *= 2.0
        for _ in range(200):
            mid = (lo + hi) / 2.0
            if chi2_cdf(mid, dof) < q:
                lo = mid
            else:
                hi = mid
        _PPF_CACHE[key] = (lo + hi) / 2.0
    return _PPF_CACHE[key]


def _clip_eigen(m, lo, hi):
    """Symmetrise and project the eigenvalues into [lo, hi]."""
    m = (m + m.T) / 2.0
    w, v = np.linalg.eigh(m)
    return (v * np.clip(w, lo, hi)) @ v.T


# --------------------------------------------------------------------------------------------- model

@dataclass
class FoundationSpec:
    """Centre and scale (one sigma) of each quantity, in raw units. Tolerances must be > 0."""
    nominals: np.ndarray
    tolerances: np.ndarray
    names: tuple = field(default=())

    def __post_init__(self):
        self.nominals = np.asarray(self.nominals, dtype=np.float64)
        self.tolerances = np.asarray(self.tolerances, dtype=np.float64)
        if self.nominals.ndim != 1 or self.nominals.size == 0 or self.nominals.shape != self.tolerances.shape:
            raise ValueError("nominals and tolerances must be non-empty 1-D arrays of the same length")
        if not (np.all(np.isfinite(self.nominals)) and np.all(np.isfinite(self.tolerances))):
            raise ValueError("nominals and tolerances must be finite")
        if np.any(self.tolerances <= 0.0):
            raise ValueError("every tolerance must be > 0")
        if not self.names:
            self.names = tuple(f"x{i + 1}" for i in range(self.nominals.size))
        if len(self.names) != self.nominals.size:
            raise ValueError("one name per quantity")

    @property
    def dim(self):
        return self.nominals.size

    def normalize(self, raw):
        return (raw - self.nominals) / self.tolerances


class AdaptiveCore:
    """Adaptive state model. Knows nothing about goals or verdicts: it predicts, measures the surprise
    and decides only whether a step is fit to learn from.

    Model: z_t = A phi_{t-1} + e_t, phi = [z; 1] (the constant lets the model hold a level away from the
    centre). A is estimated by recursive least squares with forgetting factor lam. S is an exponentially
    weighted covariance of the normalised innovations e / sqrt(1 + phi' P phi), which accounts for the
    uncertainty of A itself.

    Non-finite inputs are missing: they are left out of the distance (chi-square dof = observed count),
    their innovation is zero, and the model's prediction stands in for them in the next regressor.

    Heuristics, said plainly: the eigenvalues of P are clipped into p_bounds after every update (it
    keeps the adaptation from stalling or exploding, at the price of RLS optimality; no bound is proven
    here), and the eigenvalues of S are floored at s_floor (a quantity that never moved must not make
    the next small move infinitely surprising). Observed-subset updates with a shared P are the usual
    multi-output approximation."""

    def __init__(self, spec, forgetting=0.95, *, A0=None, P0=None, S0=None, warmup=0, gate_p=0.001,
                 regime_after=5, relearn=10, p_bounds=(1e-3, 10.0), s_floor=1e-2, s_forgetting=0.99,
                 shrink=0.3, recover_p=0.05):
        if not isinstance(spec, FoundationSpec):
            raise TypeError("spec must be a FoundationSpec")
        if not 0.5 <= forgetting < 1.0:
            raise ValueError("forgetting factor must be in [0.5, 1)")
        if not 0.0 < gate_p < 1.0 or not 0.0 < recover_p < 1.0:
            raise ValueError("gate_p and recover_p must be in (0, 1)")
        if regime_after < 1 or relearn < 0 or warmup < 0:
            raise ValueError("regime_after >= 1, relearn >= 0 and warmup >= 0")
        if not 0.0 < p_bounds[0] < p_bounds[1] or s_floor <= 0.0:
            raise ValueError("0 < p_min < p_max and s_floor > 0")
        if not 0.5 <= s_forgetting < 1.0 or not 0.0 <= shrink <= 1.0:
            raise ValueError("s_forgetting in [0.5, 1) and shrink in [0, 1]")
        self.spec = spec
        self.dim = spec.dim
        n, m = self.dim, self.dim + 1
        self.lam = float(forgetting)
        self.lam_s = float(s_forgetting)
        self.shrink = float(shrink)
        self.p_min, self.p_max = float(p_bounds[0]), float(p_bounds[1])
        self.s_floor = float(s_floor)
        self.gate_p = float(gate_p)
        self.regime_after = int(regime_after)
        self.relearn_steps = int(relearn)
        self.warmup = int(warmup)
        self.A = self._matrix(A0, (n, m), np.hstack([np.eye(n), np.zeros((n, 1))]))
        self.P = _clip_eigen(self._matrix(P0, (m, m), np.eye(m)), self.p_min, self.p_max)
        self.S = _clip_eigen(self._matrix(S0, (n, n), np.eye(n)), self.s_floor, np.inf)
        self.base = (self.A.copy(), self.P.copy(), self.S.copy())   # the calibrated baseline
        self.recover_p = float(recover_p)
        self.shifted = False     # in a regime other than the baseline
        self.prev_base = None    # the baseline's own prediction chain while shifted
        self.prev = None
        self.steps = 0           # steps with a prediction
        self.gated_run = 0       # consecutive gated steps
        self.relearn_left = 0

    @staticmethod
    def _matrix(given, shape, default):
        if given is None:
            return default.astype(np.float64)
        arr = np.array(given, dtype=np.float64)
        if arr.shape != shape or not np.all(np.isfinite(arr)):
            raise ValueError(f"matrix must be finite with shape {shape}")
        return arr

    def step(self, raw_x):
        x = np.asarray(raw_x, dtype=np.float64)
        if x.shape != (self.dim,):
            raise ValueError(f"expected {self.dim} values, got shape {x.shape}")
        obs = np.isfinite(x)
        z = np.full(self.dim, np.nan)
        z[obs] = self.spec.normalize(x)[obs]
        out = {"z_state": z, "observed": obs, "dof": int(obs.sum()), "mahalanobis_sq": None,
               "innovation": np.full(self.dim, np.nan), "contributions": np.full(self.dim, np.nan),
               "z_pred": None, "gate_threshold": None, "gated": False, "regime_shift": False, "recovered": False,
               "parameter_drift": 0.0, "inflation": None}
        if not obs.any():
            out["phase"] = "no_data"                      # nothing to learn from, state unchanged
            return out
        if self.prev is None:
            self.prev = np.where(obs, z, 0.0)             # an unobserved first value starts at the centre
            out["phase"] = "init"
            return out

        idx = np.flatnonzero(obs)
        phi = np.append(self.prev, 1.0)
        z_pred, e, infl, d2, contrib, et, s_oo = self._surprise(z, obs, idx, phi, self.A, self.P, self.S)
        gate = chi2_ppf(1.0 - self.gate_p, len(idx))

        if self.shifted:                                  # back to the calibrated baseline?
            phi_b = np.append(self.prev_base, 1.0)
            zb, eb, infl_b, d2b, contrib_b, _, _ = self._surprise(z, obs, idx, phi_b, *self.base)
            self.prev_base = zb
            if d2b <= chi2_ppf(1.0 - self.recover_p, len(idx)):
                self.A, self.P, self.S = (m.copy() for m in self.base)
                self.shifted, self.prev_base, self.gated_run, self.relearn_left = False, None, 0, 0
                self.prev = np.where(obs, z, zb)
                self.steps += 1
                out.update({"phase": "recovered", "z_pred": zb, "innovation": np.where(obs, eb, np.nan),
                            "mahalanobis_sq": d2b, "contributions": contrib_b, "gate_threshold": gate,
                            "inflation": infl_b, "recovered": True})
                return out

        if self.steps < self.warmup:
            phase = "warmup"
        elif self.relearn_left > 0:
            phase = "relearn"
            self.relearn_left -= 1
        else:
            phase = "tracking"
        self.steps += 1

        gated = phase == "tracking" and d2 > gate
        regime = False
        drift = 0.0
        if gated:
            self.gated_run += 1
            if self.gated_run >= self.regime_after:      # persistent: a new regime, not an outlier
                gated, regime = False, True
        else:
            self.gated_run = 0

        if gated:
            self.prev = z_pred                            # the outlier is not the next regressor
        elif regime:
            # Re-anchor the level and keep the learned dynamics: the constant column becomes (I - A_z) z,
            # so z is the model's new fixed point. S keeps its scale (the jump is not noise). The baseline
            # stays in self.base, and its own prediction chain starts from the last clean state.
            if not self.shifted:
                self.prev_base = self.prev.copy()
            zf = np.where(obs, z, z_pred)
            a_prev = self.A.copy()
            self.A[:, -1] = (np.eye(self.dim) - self.A[:, :-1]) @ zf
            drift = float(np.linalg.norm(self.A - a_prev, ord="fro"))
            self.shifted, self.gated_run, self.relearn_left = True, 0, self.relearn_steps
            self.prev = zf
        else:
            s_new = self.S.copy()
            s_new[np.ix_(idx, idx)] = self.lam_s * s_oo + (1.0 - self.lam_s) * np.outer(et[idx], et[idx])
            self.S = _clip_eigen(s_new, self.s_floor, np.inf)
            Pphi = self.P @ phi
            k = Pphi / (self.lam + float(phi @ Pphi))
            a_prev = self.A
            self.A = self.A + np.outer(e, k)
            self.P = _clip_eigen((self.P - np.outer(k, Pphi)) / self.lam, self.p_min, self.p_max)
            drift = float(np.linalg.norm(self.A - a_prev, ord="fro"))
            self.prev = np.where(obs, z, z_pred)

        out.update({"phase": phase, "z_pred": z_pred, "innovation": np.where(obs, e, np.nan),
                    "mahalanobis_sq": d2, "contributions": contrib, "gate_threshold": gate, "gated": gated,
                    "regime_shift": regime, "parameter_drift": drift, "inflation": infl})
        return out

    def _surprise(self, z, obs, idx, phi, A, P, S):
        """Prediction, innovation and its squared Mahalanobis distance over the observed quantities."""
        z_pred = A @ phi
        e = np.where(obs, z - z_pred, 0.0)
        infl = 1.0 + float(phi @ P @ phi)
        et = e / math.sqrt(infl)
        s_oo = S[np.ix_(idx, idx)]
        s_used = (1.0 - self.shrink) * s_oo + self.shrink * np.diag(np.diag(s_oo))
        w = np.linalg.solve(s_used, et[idx])              # S is kept positive definite: solve, no inverse
        d2 = float(et[idx] @ w)
        contrib = np.full(self.dim, np.nan)
        contrib[idx] = et[idx] * w                        # sums to d2; a share can be negative (correlation)
        return z_pred, e, infl, d2, contrib, et, s_oo


VERDICTS = ("INVALID_INPUT", "INIT", "WARMUP", "CRITICAL_ANOMALY", "REGIME_SHIFT", "RECOVERED",
            "WARNING_DRIFT", "ADAPTING", "GOAL_MISSED", "OK")


class ExplainableAdvisor:
    """Holds the explicit goals and the alarm levels; turns one core output into a verdict and reasons.

    Two axes are always reported side by side, so neither hides the other:
      dynamics  OK / WARNING / CRITICAL: the innovation's d2 against chi-square quantiles for the
                observed dof (p_warn, p_crit);
      goal      MET / MISSED / NONE: MET iff every foundation that has a goal is within goal_tol sigma of
                it (max norm, so the per-foundation reasons and the axis can never disagree).
    One verdict, by this precedence: INVALID_INPUT, INIT, WARMUP, CRITICAL_ANOMALY, REGIME_SHIFT,
    RECOVERED, WARNING_DRIFT, ADAPTING, GOAL_MISSED, OK. RECOVERED means the core found the step back
    within the calibrated baseline (its d2 is measured against that baseline)."""

    def __init__(self, spec, target_raw=None, goal_tolerance_z=1.5, p_warn=0.05, p_crit=0.001, top=3):
        if not 0.0 < p_crit < p_warn < 1.0:
            raise ValueError("0 < p_crit < p_warn < 1")
        if not goal_tolerance_z > 0.0:
            raise ValueError("goal tolerance must be > 0")
        self.spec = spec
        self.dim = spec.dim
        tgt = np.full(self.dim, np.nan) if target_raw is None else np.asarray(target_raw, dtype=np.float64)
        if tgt.shape != (self.dim,) or np.any(np.isinf(tgt)):
            raise ValueError("target must have one finite value or NaN (no goal) per foundation")
        self.target_raw = tgt
        self.target_z = spec.normalize(tgt)
        self.goal_tol = float(goal_tolerance_z)
        self.p_warn, self.p_crit, self.top = p_warn, p_crit, top

    def thresholds(self, dof):
        return chi2_ppf(1.0 - self.p_warn, dof), chi2_ppf(1.0 - self.p_crit, dof)

    def evaluate(self, core_out):
        names = self.spec.names
        z, obs = core_out["z_state"], core_out["observed"]
        missing = [names[i] for i in range(self.dim) if not obs[i]]
        rep = {"verdict": None, "dynamics": None, "goal": "NONE", "mahalanobis_sq": None, "dof": core_out["dof"],
               "warn_threshold": None, "crit_threshold": None, "goal_error_max_sigma": None,
               "parameter_drift": round(core_out["parameter_drift"], 4), "missing": missing, "explanations": []}

        has_goal = np.isfinite(self.target_z) & obs
        if has_goal.any():
            ge = np.where(has_goal, z - self.target_z, 0.0)
            worst = float(np.max(np.abs(ge[has_goal])))
            rep["goal_error_max_sigma"] = round(worst, 2)
            rep["goal"] = "MET" if worst <= self.goal_tol else "MISSED"
            for i in np.flatnonzero(has_goal):
                if abs(ge[i]) > self.goal_tol:
                    raw = self.spec.nominals[i] + z[i] * self.spec.tolerances[i]
                    rep["explanations"].append(
                        f"goal: {names[i]} = {raw:.4g}, goal {self.target_raw[i]:.4g} ({ge[i]:+.2f} sigma)")

        phase = core_out["phase"]
        if phase == "no_data":
            rep.update(verdict="INVALID_INPUT", explanations=["no finite quantity in this step"])
            return rep
        if phase == "init":
            rep["verdict"] = "INIT"
            rep["explanations"].insert(0, "first step: nothing to predict from")
            return rep

        d2, dof = core_out["mahalanobis_sq"], core_out["dof"]
        warn, crit = self.thresholds(dof)
        rep.update(mahalanobis_sq=round(d2, 2), warn_threshold=round(warn, 2), crit_threshold=round(crit, 2))
        rep["dynamics"] = "CRITICAL" if d2 > crit else "WARNING" if d2 > warn else "OK"
        if rep["dynamics"] != "OK":
            c = core_out["contributions"]
            order = [i for i in np.argsort(-np.nan_to_num(c, nan=-np.inf)) if obs[i] and c[i] > 0][:self.top]
            rep["explanations"] = [f"surprise: {names[i]} {core_out['innovation'][i]:+.2f} sigma against "
                                   f"prediction ({100 * c[i] / d2:.0f}% of d2)" for i in order] + rep["explanations"]
        if phase == "warmup":
            rep["verdict"] = "WARMUP"
        elif rep["dynamics"] == "CRITICAL" and not core_out["regime_shift"]:
            rep["verdict"] = "CRITICAL_ANOMALY"
            if core_out["gated"]:
                rep["explanations"].append("model not updated in this step (gate)")
        elif core_out["regime_shift"]:
            rep["verdict"] = "REGIME_SHIFT"
            rep["explanations"].append("persistent change accepted as a new regime; the model relearns")
        elif core_out["recovered"]:
            rep["verdict"] = "RECOVERED"
            rep["explanations"].append("back within the calibrated baseline; the baseline model is restored")
        elif rep["dynamics"] == "WARNING":
            rep["verdict"] = "WARNING_DRIFT"
        elif phase == "relearn":
            rep["verdict"] = "ADAPTING"
        elif rep["goal"] == "MISSED":
            rep["verdict"] = "GOAL_MISSED"
        else:
            rep["verdict"] = "OK"
        return rep


# --------------------------------------------------------------------------------------------- calibration

def calibrate(x_raw, names, abs_floors, forgetting=0.95, rel_floor=0.05, ridge=10.0, a_prior=0.5, shrink=0.2,
              s_floor=1e-2, p_bounds=(1e-3, 10.0)):
    """From a (T, n) array of calibration steps (NaN = missing): robust centre and scale, A by ridge
    regression towards a_prior * I, S from the in-sample residuals (shrunk towards its diagonal) and P at
    the steady state of RLS with this forgetting factor. Returns (spec, A0, P0, S0, info)."""
    x = np.asarray(x_raw, dtype=np.float64)
    if x.ndim != 2 or x.shape[1] != len(names) or x.shape[0] < 3:
        raise ValueError("calibration needs at least 3 steps of one value per foundation")
    x = np.where(np.isfinite(x), x, np.nan)
    n = x.shape[1]
    never = [names[i] for i in range(n) if not np.isfinite(x[:, i]).any()]
    with np.errstate(all="ignore"):
        med = np.where(np.isfinite(x).any(axis=0), np.nanmedian(np.where(np.isfinite(x), x, np.nan), axis=0), 0.0)
        mad = np.array([np.nanmedian(np.abs(x[:, i] - med[i])) if np.isfinite(x[:, i]).any() else 0.0
                        for i in range(n)])
    tol = np.maximum.reduce([1.4826 * mad, rel_floor * np.abs(med), np.asarray(abs_floors, dtype=np.float64)])
    spec = FoundationSpec(med, tol, tuple(names))
    z = spec.normalize(x)
    zf = np.where(np.isfinite(z), z, 0.0)
    phi = np.hstack([zf[:-1], np.ones((len(zf) - 1, 1))])
    y, ym = zf[1:], np.isfinite(z[1:])
    a0 = np.hstack([a_prior * np.eye(n), np.zeros((n, 1))])
    g = phi.T @ phi + ridge * np.eye(n + 1)
    a = np.linalg.solve(g, phi.T @ y + ridge * a0.T).T
    r = np.where(ym, y - phi @ a.T, 0.0)
    cnt = ym.astype(float).T @ ym.astype(float)
    with np.errstate(all="ignore"):
        s = np.where(cnt > 1, (r.T @ r) / np.maximum(cnt - 1, 1), 0.0)
    np.fill_diagonal(s, np.maximum(np.diag(s), s_floor))
    s = (1.0 - shrink) * s + shrink * np.diag(np.diag(s))
    s = _clip_eigen(s, s_floor, np.inf)
    lam = forgetting
    p = _clip_eigen((1.0 - lam) * np.linalg.inv(phi.T @ phi / len(phi) + 1e-3 * np.eye(n + 1)), *p_bounds)
    info = {"steps": int(x.shape[0]), "never_observed": never,
            "nominals": {nm: round(float(v), 6) for nm, v in zip(names, med)},
            "tolerances": {nm: round(float(v), 6) for nm, v in zip(names, tol)}}
    return spec, a, p, s, info


# --------------------------------------------------------------------------------------------- run features

FOUNDATIONS = (
    # key, Russian label (the original names), what is measured, unit, smallest scale in raw units
    ("physics", "Физика (энергия)", "monitor core CPU time per received frame", "us", 1.0),
    ("time", "Время (шаг)", "median skew of the windows closed in the bin", "ms", 0.05),
    ("signal", "Сигнал (поток)", "accepted frames per second", "1/s", 1.0),
    ("technology", "Технология (КПД)", "accepted / offered frames over all batch attempts", "ratio", 0.05),
    ("algorithm", "Алгоритм (сходимость)", "share of closed windows with a decided verdict (PASS or FAIL)",
     "ratio", 0.1),
    ("environment", "Среда (поле)", "largest frame age as a share of its source's max_age", "ratio", 0.05),
    ("process", "Процесс (отклик)", "median verdict latency (window close - reference time)", "ms", 1.0),
)
NAMES = tuple(f[0] for f in FOUNDATIONS)
ABS_FLOORS = tuple(f[4] for f in FOUNDATIONS)


def floors_for(cal_x, bin_ns):
    """Smallest scales. The frame rate is a count: its scale is at least the Poisson spread of the
    calibration's median count per bin, sqrt(n) / bin. Without it, frames that cross a bin boundary
    (16 frames, then 14, then 18) read as 3-sigma changes: on the QNX normal runs this one rule halved
    the single-bin alarms."""
    floors = list(ABS_FLOORS)
    i = NAMES.index("signal")
    col = cal_x[:, i][np.isfinite(cal_x[:, i])]
    sec = bin_ns / 1e9
    if col.size:
        floors[i] = max(floors[i], math.sqrt(max(float(np.median(col)) * sec, 1.0)) / sec)
    return floors


def default_bin_ns(run):
    sources, _, _, groups = run["config"]
    periods = []
    for g in groups.values():
        rate = sources.get(g["_reference"], {}).get("rate_hz")
        try:
            if rate and float(rate) > 0:
                periods.append(1e9 / float(rate))
        except ValueError:
            pass
    return int(max(periods)) if periods else 100_000_000


def _median(v):
    return float(np.median(v)) if v else math.nan


def run_features(run, bin_ns=None):
    """Seven quantities per complete bin of the monitor's arrival time. The last, partial bin is left out
    (its rates would read as a drop). Returns a dict with X (bins x 7, NaN = missing), bin edges, the
    arbiter's verdicts per bin and the injected faults found in scenario.csv (synthetic runs only)."""
    sources, _, _, _ = run["config"]
    bin_ns = int(bin_ns or default_bin_ns(run))
    if bin_ns <= 0:
        raise ValueError("bin must be > 0")
    max_age = {}
    for sid, s in sources.items():
        if s.get("max_age"):
            v = ar.parse_duration(s["max_age"].strip())
            if v > 0:
                max_age[sid] = v
    times = [e["arrival_ns"] for e in run["events"]] + [b["arrival_ns"] for b in run["batches"]]
    if not times:
        raise ValueError("the run has no events")
    t0, t1 = min(times), max(times)
    nb = (t1 - t0) // bin_ns
    if nb < 3:
        raise ValueError(f"the run spans fewer than 3 bins of {bin_ns} ns; use a shorter --bin")

    def slot(t):
        i = (t - t0) // bin_ns
        return i if 0 <= i < nb else None

    core_ns, offered, accepted = np.zeros(nb), np.zeros(nb), np.zeros(nb)
    has_batch = np.zeros(nb, dtype=bool)
    for b in run["batches"]:
        i = slot(b["arrival_ns"])
        if i is not None:
            has_batch[i] = True
            core_ns[i] += b["core_ns"]
            offered[i] += b["frames"]
            accepted[i] += b["accepted"]
    flow = np.zeros(nb)
    age = np.full(nb, np.nan)
    for e in run["events"]:
        i = slot(e["arrival_ns"])
        if i is None:
            continue
        if e["event_type"] == "ACCEPT":
            flow[i] += 1
        if e["age_ns"] is not None and e["source_id"] in max_age:
            u = e["age_ns"] / max_age[e["source_id"]]
            age[i] = u if not np.isfinite(age[i]) else max(age[i], u)
    skews, decided, closed, lat = ([[] for _ in range(nb)] for _ in range(4))
    verdicts = [Counter() for _ in range(nb)]
    for w in run["windows"]:
        i = slot(w["closed_arrival_ns"])
        if i is None:
            continue
        closed[i].append(1)
        decided[i].append(1 if w["verdict"] in ("PASS", "FAIL") else 0)
        verdicts[i][w["verdict"]] += 1
        if w["skew_ns"] is not None:
            skews[i].append(w["skew_ns"] / 1e6)
        if w["ref_ns"] is not None:
            lat[i].append((w["closed_arrival_ns"] - w["ref_ns"]) / 1e6)
    x = np.full((nb, len(NAMES)), np.nan)
    sec = bin_ns / 1e9
    for i in range(nb):
        if has_batch[i] and offered[i] > 0:
            x[i, 0] = core_ns[i] / offered[i] / 1e3
            x[i, 3] = accepted[i] / offered[i]
        x[i, 1] = _median(skews[i])
        x[i, 2] = flow[i] / sec
        x[i, 4] = (sum(decided[i]) / len(decided[i])) if decided[i] else math.nan
        x[i, 5] = age[i]
        x[i, 6] = _median(lat[i])
    return {"X": x, "t0_ns": t0, "bin_ns": bin_ns, "bins": nb, "verdicts": verdicts,
            "faults": scenario_faults(run, t0, bin_ns, nb)}


def scenario_faults(run, t0, bin_ns, nb):
    """Spans of the faults injected by the scenario's [fault] sections (synthetic runs only; empty for real
    data), in seconds from t0. Frame k of a source is planned at phase + k / rate + latency (+ the delay
    of a delay fault); on QNX the planned send time is mapped to the monitor's arrival time through
    ipc.csv (the first request sent at or after it), on the host through the virtual clock."""
    sources, _, faults, _ = run["config"]
    sent0 = min((f["send_offset_ns"] for f in run["scenario"]), default=0)
    sched = sorted((r["send_offset_ns"], r["server_receive_ns"]) for r in run.get("ipc") or [])
    first_arrival = min((b["arrival_ns"] for b in run["batches"]), default=t0)

    def run_s(tau):
        if sched:
            i = bisect.bisect_left(sched, (tau, -1))
            arrival = sched[min(i, len(sched) - 1)][1]
        else:
            arrival = first_arrival + tau - sent0
        return round((arrival - t0) / 1e9, 3)

    out = []
    for fid, f in sorted(faults.items()):
        try:
            sid = int(f["source"])
            src = sources[sid]
            rate = float(src["rate_hz"])
            base = ar.parse_duration(src.get("phase", "0").strip()) + ar.parse_duration(src.get("latency", "0").strip())
            at, count = int(f["at"]), int(f.get("count", "1"))
            extra = ar.parse_duration(f["value"].strip()) if f.get("type") == "delay" and f.get("value") else 0
        except (KeyError, ValueError, ar.StrictError):
            continue
        if rate <= 0:
            continue
        lo = base + extra + at * 1e9 / rate
        hi = base + extra + (at + max(count, 1) - 1) * 1e9 / rate
        out.append({"fault_id": fid, "type": f.get("type", "?"), "source": src.get("name", str(sid)),
                    "start_s": run_s(lo), "end_s": run_s(hi)})
    return out


def source_signature(run):
    return {sid: (s.get("name"), s.get("domain"), s.get("rate_hz")) for sid, s in run["config"][0].items()}


# --------------------------------------------------------------------------------------------- analysis

ALARM = ("CRITICAL_ANOMALY", "REGIME_SHIFT")


def analyse(run, cal_run=None, bin_ns=None, warmup=15, regime_after=None, goals=None, forgetting=0.95,
            goal_tol=1.5, min_bins=2):
    feats = run_features(run, bin_ns)
    x, nb, bin_ns = feats["X"], feats["bins"], feats["bin_ns"]
    if cal_run is not None:
        cal = run_features(cal_run, bin_ns)["X"]
        start, cal_label = 0, f"run {cal_run['receipt']['run_id']} ({len(cal)} bins)"
    else:
        if nb < warmup + 3:
            raise ValueError(f"{nb} bins: too short to calibrate on {warmup} warm-up bins; use --calibration")
        cal, start, cal_label = x[:warmup], warmup, f"self: the first {warmup} bins of this run (weaker)"
    spec, a0, p0, s0, info = calibrate(cal, NAMES, floors_for(cal, bin_ns), forgetting=forgetting)
    if regime_after is None:
        regime_after = max(5, int(round(2e9 / bin_ns)))      # 2 s of persistent change
    core = AdaptiveCore(spec, forgetting, A0=a0, P0=p0, S0=s0, warmup=0, regime_after=regime_after,
                        relearn=regime_after)
    target = np.full(len(NAMES), np.nan)
    target[NAMES.index("technology")] = 1.0                    # every offered frame accepted
    target[NAMES.index("algorithm")] = 1.0                     # every window decided
    for k, v in (goals or {}).items():
        if k not in NAMES:
            raise ValueError(f"unknown foundation {k!r}; one of {', '.join(NAMES)}")
        target[NAMES.index(k)] = v
    adv = ExplainableAdvisor(spec, target, goal_tolerance_z=goal_tol)

    steps = []
    for i in range(start, nb):
        rep = adv.evaluate(core.step(x[i]))
        rep["bin"] = i
        rep["t_s"] = round(i * bin_ns / 1e9, 3)
        rep["arbiter"] = dict(feats["verdicts"][i])
        rep["values"] = {nm: (None if not np.isfinite(v) else round(float(v), 6)) for nm, v in zip(NAMES, x[i])}
        steps.append(rep)

    counts = Counter(s["verdict"] for s in steps)
    incidents = []
    for s in steps:
        if s["verdict"] not in ALARM:
            continue
        if incidents and s["bin"] - incidents[-1]["_last"] <= 1:
            inc = incidents[-1]
        else:
            inc = {"_first": s["bin"], "_last": s["bin"], "_d2": 0.0, "_who": Counter(), "_arb": Counter(),
                   "_verdicts": Counter()}
            incidents.append(inc)
        inc["_last"] = s["bin"]
        inc["_d2"] = max(inc["_d2"], s["mahalanobis_sq"])
        inc["_verdicts"][s["verdict"]] += 1
        for e in s["explanations"]:
            if e.startswith("surprise: "):
                inc["_who"][e.split()[1]] += 1
    out_inc, isolated = [], []
    for inc in incidents:
        if inc["_last"] - inc["_first"] + 1 < min_bins:
            isolated.append(round(inc["_first"] * bin_ns / 1e9, 3))
            continue
        lo, hi = inc["_first"], inc["_last"]
        arb = Counter()
        for i in range(lo, hi + 1):
            arb.update(feats["verdicts"][i])
        t_lo, t_hi = lo * bin_ns / 1e9, (hi + 1) * bin_ns / 1e9
        nxt = next((o["_first"] for o in incidents if o["_first"] > hi), nb)
        rec = next((st["t_s"] for st in steps if hi < st["bin"] < nxt and st["verdict"] == "RECOVERED"), None)
        faults = [f"{f['type']} {f['source']}" for f in feats["faults"]
                  if f["start_s"] - bin_ns / 1e9 <= t_hi and f["end_s"] + 1.0 >= t_lo]
        decided_bad = arb.get("FAIL", 0) + arb.get("INDETERMINATE", 0)
        out_inc.append({
            "start_s": round(t_lo, 3), "end_s": round(t_hi, 3), "bins": hi - lo + 1,
            "verdicts": dict(inc["_verdicts"]), "peak_mahalanobis_sq": round(inc["_d2"], 1),
            "foundations": [k for k, _ in inc["_who"].most_common(3)],
            "arbiter_windows": dict(arb), "recovered_s": rec,
            "arbiter_relation": ("FAIL or INDETERMINATE windows in the same span" if decided_bad else
                                 "every window in this span is PASS: the change is outside the verdicts"),
            "injected_faults_nearby": faults})

    first_alarm = out_inc[0]["start_s"] if out_inc else None
    first_bad = next((round(i * bin_ns / 1e9, 3) for i in range(start, nb)
                      if feats["verdicts"][i].get("FAIL") or feats["verdicts"][i].get("INDETERMINATE")), None)
    return {
        "schema": SCHEMA, "experimental": True,
        "note": ("Advisory, offline: an adaptive state model over seven run-level quantities. "
                 "Window verdicts are unaffected and the arbiter never reads this."),
        "run": run["receipt"]["run_id"], "receipt_sha256": run["receipt"]["sha256"],
        "calibration": cal_label, "calibration_detail": info,
        "bin_ns": bin_ns, "bins_analysed": len(steps), "forgetting": forgetting,
        "regime_after_bins": regime_after, "incident_min_bins": min_bins, "goal_tolerance_sigma": goal_tol,
        "goals": {nm: float(v) for nm, v in zip(NAMES, target) if np.isfinite(v)},
        "foundations": [{"key": k, "label_ru": ru, "metric": m, "unit": u} for k, ru, m, u, _ in FOUNDATIONS],
        "verdict_counts": dict(counts), "incidents": out_inc, "isolated_alarms_s": isolated,
        "first_incident_s": first_alarm, "first_fail_or_indeterminate_window_s": first_bad,
        "injected_faults": feats["faults"], "steps": steps}


def _goal_arg(text):
    k, sep, v = text.partition("=")
    if not sep:
        raise argparse.ArgumentTypeError("use NAME=VALUE")
    try:
        val = float(v)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a number: {v!r}") from None
    if not math.isfinite(val):
        raise argparse.ArgumentTypeError("goal must be finite")
    return k.strip(), val


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--calibration", help="a normal run of the same configuration (recommended)")
    ap.add_argument("--bin", help="bin width, e.g. 100ms (default: the longest reference period)")
    ap.add_argument("--warmup", type=int, default=15, help="self-calibration bins without --calibration")
    ap.add_argument("--min-bins", type=int, default=2, help="alarm bins that make an incident (default 2)")
    ap.add_argument("--regime-after", type=int, help="gated bins before a change is a new regime (default 2 s)")
    ap.add_argument("--goal", action="append", type=_goal_arg, default=[], help="NAME=VALUE in raw units")
    ap.add_argument("--json")
    ap.add_argument("--steps", action="store_true", help="print every non-OK bin")
    a = ap.parse_args()
    try:
        run = ar.load_run(a.run_dir, a.mode)
        cal = ar.load_run(a.calibration, a.mode) if a.calibration else None
        if cal is not None and source_signature(cal) != source_signature(run):
            raise ar.StrictError("the calibration run has other sources")
        bin_ns = ar.parse_duration(a.bin) if a.bin else None
        if a.warmup < 10 or a.min_bins < 1:
            raise ValueError("--warmup must be >= 10 and --min-bins >= 1")
        res = analyse(run, cal, bin_ns, a.warmup, a.regime_after, dict(a.goal), min_bins=a.min_bins)
    except (ar.StrictError, ValueError) as exc:
        print(f"log_advisor: REJECTED: {exc}", file=sys.stderr)
        return 2
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=1, ensure_ascii=False)
    print(f"{res['run']}: {res['bins_analysed']} bins of {res['bin_ns'] / 1e6:g} ms; calibration {res['calibration']}")
    print("  " + ", ".join(f"{k} {res['verdict_counts'].get(k, 0)}" for k in VERDICTS if res["verdict_counts"].get(k)))
    for inc in res["incidents"]:
        print(f"  INCIDENT {inc['start_s']:.2f}-{inc['end_s']:.2f} s, peak d2 {inc['peak_mahalanobis_sq']}, "
              f"{'/'.join(inc['foundations']) or '-'}; arbiter {inc['arbiter_windows'] or 'no window'}"
              + (f"; back to baseline at {inc['recovered_s']:.2f} s" if inc["recovered_s"] is not None else "")
              + (f"; injected: {', '.join(inc['injected_faults_nearby'])}" if inc["injected_faults_nearby"] else ""))
    if not res["incidents"]:
        print("  no incident")
    if res["isolated_alarms_s"]:
        print(f"  isolated one-bin alarms (not incidents): {len(res['isolated_alarms_s'])} at "
              + ", ".join(f"{t:.2f}" for t in res["isolated_alarms_s"]) + " s")
    if a.steps:
        for s in res["steps"]:
            if s["verdict"] not in ("OK", "INIT"):
                print(f"   {s['t_s']:7.2f} s {s['verdict']:<16} d2 {s['mahalanobis_sq']}  " + "; ".join(s["explanations"]))
    print(res["note"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
