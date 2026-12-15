#!/usr/bin/env python3
"""Offline log advisor: an adaptive state model over run-level quantities (experimental).

    log_advisor.py RUN --mode host|qnx [--calibration NORMAL_RUN] [--operating-mode RUN ...]
                   [--physical CSV [--calibration-physical CSV]] [--accept-regime-at SECONDS ...]
                   [--allow-unclean-calibration] [--bin DURATION] [--warmup N] [--min-bins N]
                   [--regime-after N] [--goal NAME=VALUE ...] [--json OUT] [--steps]

The run is read once through analyze_run.load_run (sizes and SHA-256 against the manifest). Its
time axis is cut into bins (default: the longest reference period of any group, so about one window
per group per bin) and each bin gives seven quantities, the "seven foundations":

    physics      PROXY: monitor core CPU time per offered frame (us)    Физика (энергия)
    time         median skew of the windows closed in the bin (ms)      Время (шаг)
    signal       accepted frames per second                             Сигнал (поток)
    technology   accepted / offered frames over all batch attempts      Технология (КПД)
    algorithm    share of closed windows with a decided verdict         Алгоритм (сходимость)
    environment  largest frame age as a share of its source's max_age   Среда (поле)
    process      median verdict latency: window close - reference time  Процесс (отклик)

No energy is measured in a run. With --physical (measured telemetry: power_w, energy_j, temp_*, ...)
physics becomes the measured mean power, the CPU proxy is kept as 'compute', and the other columns
are added as 'phys:<name>'. A quantity with nothing to measure in a bin is missing, not zero.

AdaptiveCore is a recursive least-squares state model z_t = A [z_{t-1}; 1] + e_t with a forgetting
factor, over the quantities normalised by a robust centre and scale. The squared Mahalanobis
distance of each innovation (over the observed quantities only) is compared with chi-square
quantiles. A step above the gate (chi-square p = 0.001 by default) does not update A or the
innovation covariance S, and the next prediction starts from the model's own prediction instead of
the outlier. A run of --regime-after gated steps re-anchors the working model, but the state is then
SHIFTED (an alarm) until a baseline fits again; a slow change the model follows is caught by a level
watch (BASELINE_DRIFT). Only a declared operating mode (--operating-mode) or an operator's decision
(--accept-regime-at) adds a baseline. ExplainableAdvisor holds the explicit goals and turns the
core's output into a verdict with reasons; it never changes the core. Each incident gets six cause
hypotheses, each CONSISTENT, NOT_SUPPORTED or UNKNOWN with its evidence, never a cause.

Calibration: --calibration takes a normal run of the same configuration (same sources); its bins
give the robust centre and scale, an initial A by ridge regression, and S from its residuals. Without
it the first --warmup bins of the run itself are used, which is weaker and is said in the output.
Calibration on a damaged state (FAIL or INDETERMINATE windows, BUSY, integrity events, a
non-stationary calibration run) is refused unless --allow-unclean-calibration.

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

    Baselines. The calibrated model is baseline 0; further declared operating modes can be added with
    add_baseline. Each baseline keeps its own prediction chain. A step the working model cannot explain
    (above the gate) is first compared with the other baselines: if one explains it, the core switches
    to it (mode_change). A persistent unexplained change (regime_after gated steps) re-anchors the working
    model so that further changes inside the new regime are still seen, but the core is then "shifted":
    no baseline describes it, and it stays shifted until a step fits a baseline again (recovered) or
    accept_regime() turns the current model into a new baseline. Nothing becomes a baseline on its own.

    Non-finite inputs are missing: they are left out of the distance (chi-square dof = observed count),
    their innovation is zero, and the model's prediction stands in for them in the next regressor.

    Heuristics, said plainly: the eigenvalues of P are clipped into p_bounds after every update (it
    keeps the adaptation from stalling or exploding, at the price of RLS optimality; no bound is proven
    here), and the eigenvalues of S are floored at s_floor (a quantity that never moved must not make
    the next small move infinitely surprising). Observed-subset updates with a shared P are the usual
    multi-output approximation."""

    def __init__(self, spec, forgetting=0.95, *, A0=None, P0=None, S0=None, warmup=0, gate_p=0.001,
                 regime_after=5, relearn=10, p_bounds=(1e-3, 10.0), s_floor=1e-2, s_forgetting=0.99,
                 shrink=0.3, recover_p=0.05, name="baseline", drift_alpha=0.2, drift_k=3.0, level=None, level_watch=None):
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
        if not 0.0 < drift_alpha <= 1.0 or drift_k <= 0.0:
            raise ValueError("drift_alpha in (0, 1] and drift_k > 0")
        self.spec = spec
        self.dim = spec.dim
        n, m = self.dim, self.dim + 1
        self.lam = float(forgetting)
        self.lam_s = float(s_forgetting)
        self.shrink = float(shrink)
        self.p_min, self.p_max = float(p_bounds[0]), float(p_bounds[1])
        self.s_floor = float(s_floor)
        self.gate_p = float(gate_p)
        self.recover_p = float(recover_p)
        self.regime_after = int(regime_after)
        self.relearn_steps = int(relearn)
        self.warmup = int(warmup)
        self.drift_alpha, self.drift_k = float(drift_alpha), float(drift_k)
        self.level_watch = (np.ones(spec.dim, bool) if level_watch is None
                            else np.asarray(level_watch, dtype=bool).reshape(spec.dim))
        self.level = None        # smoothed state over the steps the model accepted
        self.A = self._matrix(A0, (n, m), np.hstack([np.eye(n), np.zeros((n, 1))]))
        self.P = _clip_eigen(self._matrix(P0, (m, m), np.eye(m)), self.p_min, self.p_max)
        self.S = _clip_eigen(self._matrix(S0, (n, n), np.eye(n)), self.s_floor, np.inf)
        self.prev = None
        self.baselines = []
        self._add(name, self.A, self.P, self.S, level)
        self.mode = 0            # index of the baseline in force; None while shifted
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

    def _add(self, name, A, P, S, level=None):
        c, sc = (np.zeros(self.dim), np.ones(self.dim)) if level is None else (
            np.array(level[0], dtype=np.float64), np.array(level[1], dtype=np.float64))
        if c.shape != (self.dim,) or sc.shape != (self.dim,):
            raise ValueError(f"level centre and scale must have {self.dim} values each")
        self.baselines.append({"name": str(name), "A": A.copy(), "P": P.copy(), "S": S.copy(),
                               "centre": np.where(np.isfinite(c), c, 0.0),
                               "scale": np.where(np.isfinite(sc) & (sc > 0), sc, 1.0),
                               "chain": None if self.prev is None else self.prev.copy()})

    def add_baseline(self, name, A0, P0, S0, level=None):
        """A declared operating mode, calibrated in the same normalisation (FoundationSpec). level: its
        (centre, scale) in normalised units, as calibrate() reports them (level_centre_z, level_scale_z);
        (0, 1) if not given."""
        n, m = self.dim, self.dim + 1
        self._add(name, self._matrix(A0, (n, m), None),
                  _clip_eigen(self._matrix(P0, (m, m), None), self.p_min, self.p_max),
                  _clip_eigen(self._matrix(S0, (n, n), None), self.s_floor, np.inf), level)
        return len(self.baselines) - 1

    def accept_regime(self, name):
        """Operator decision: the current model, at the current smoothed level, becomes a new baseline and
        the core leaves the shifted or drifted state. Never called by the core itself. Returns the new
        baseline's index."""
        lvl = self.level if self.level is not None else self.prev
        self._add(name, self.A, self.P, self.S, (lvl, self.baselines[self.mode or 0]["scale"]))
        self.mode = len(self.baselines) - 1
        self.gated_run = 0
        return self.mode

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
               "mode_change": False, "shifted": self.mode is None, "mode": self._mode_name(),
               "baseline_mahalanobis_sq": None, "baseline_contributions": None,
               "parameter_drift": 0.0, "inflation": None, "level_offset": None, "drifted": False}
        if not obs.any():
            out["phase"] = "no_data"                      # nothing to learn from, state unchanged
            return out
        if self.prev is None:
            self.prev = np.where(obs, z, 0.0)             # an unobserved first value starts at the centre
            for b in self.baselines:
                b["chain"] = self.prev.copy()
            self.level = self.baselines[self.mode or 0]["centre"].copy()   # a start-up bin is not a level
            out["phase"] = "init"
            return out

        idx = np.flatnonzero(obs)
        phi = np.append(self.prev, 1.0)
        z_pred, e, infl, d2, contrib, et, s_oo = self._surprise(z, obs, idx, phi, self.A, self.P, self.S)
        gate = chi2_ppf(1.0 - self.gate_p, len(idx))
        fit = chi2_ppf(1.0 - self.recover_p, len(idx))
        cand = []                                         # every baseline's own view of this step
        for k, b in enumerate(self.baselines):
            chain = b["chain"] if b["chain"] is not None else self.prev
            zb, eb, infl_b, d2b, cb, _, _ = self._surprise(z, obs, idx, np.append(chain, 1.0), b["A"], b["P"], b["S"])
            cand.append((d2b, k, zb, eb, infl_b, cb))
        best = min(cand, key=lambda c: c[0])
        ref = cand[0] if self.mode is None else cand[self.mode]
        out.update(baseline_mahalanobis_sq=float(min(c[0] for c in cand)), baseline_contributions=best[5])

        def switch(c, phase):                             # restore a baseline that explains this step
            d2b, k, zb, eb, infl_b, cb = c
            b = self.baselines[k]
            self.A, self.P, self.S = b["A"].copy(), b["P"].copy(), b["S"].copy()
            self.mode, self.gated_run, self.relearn_left = k, 0, 0
            self.prev = np.where(obs, z, zb)
            self.level = b["centre"].copy()                # the level starts again inside that baseline
            for o in cand:
                self.baselines[o[1]]["chain"] = self.prev.copy() if o[1] == k else o[2]
            self.steps += 1
            out.update({"phase": phase, "z_pred": zb, "innovation": np.where(obs, eb, np.nan), "mahalanobis_sq": d2b,
                        "contributions": cb, "gate_threshold": gate, "inflation": infl_b, "shifted": False,
                        "mode": b["name"], phase: True})
            return out

        if self.mode is None and best[0] <= fit:
            return switch(best, "recovered" if best[1] == 0 else "mode_change")
        if self.mode is not None and self.steps >= self.warmup and self.relearn_left == 0 and d2 > gate:
            other = [c for c in cand if c[1] != self.mode and c[0] <= fit]
            if other:
                return switch(min(other, key=lambda c: c[0]), "mode_change")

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
            if self.gated_run >= self.regime_after:      # persistent and unexplained: a regime of its own
                gated, regime = False, True
        else:
            self.gated_run = 0

        if gated:
            self.prev = z_pred                            # the outlier is not the next regressor
        elif regime:
            # Re-anchor the level and keep the learned dynamics: the constant column becomes (I - A_z) z,
            # so z is the working model's fixed point. S keeps its scale (the jump is not noise). Every
            # baseline stays as calibrated, and the core is now shifted: it is not a new normal.
            zf = np.where(obs, z, z_pred)
            a_prev = self.A.copy()
            self.A[:, -1] = (np.eye(self.dim) - self.A[:, :-1]) @ zf
            drift = float(np.linalg.norm(self.A - a_prev, ord="fro"))
            self.mode, self.gated_run, self.relearn_left = None, 0, self.relearn_steps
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
        # The baseline in force follows the observations unless this step was refused; the others (and all
        # of them while shifted) keep predicting from their own chains.
        for c in cand:
            follow = self.mode is not None and c[1] == self.mode and not gated and not regime
            self.baselines[c[1]]["chain"] = self.prev.copy() if follow else c[2]
        if self.mode is not None:
            out["baseline_mahalanobis_sq"] = float(ref[0])
            out["baseline_contributions"] = ref[5]

        # Slow drift. The working model follows a slow change without ever being surprised, so the level
        # is also watched: an exponential average of the accepted steps (refused outliers left out), held
        # against the baseline's own level (centre and spread). Away by more than drift_k spreads = drifted.
        # One step moves the level by at most drift_alpha * 2 drift_k spreads: one odd value cannot trip it.
        if regime:
            self.level = np.where(obs, z, self.level)
        elif not gated:
            b = self.baselines[self.mode if self.mode is not None else 0]
            a, c, w = self.drift_alpha, b["centre"], 2 * self.drift_k * b["scale"]
            zc = np.clip(z, c - w, c + w) if self.mode is not None else z
            self.level = np.where(obs, (1.0 - a) * self.level + a * zc, self.level)
        if self.mode is not None:
            b = self.baselines[self.mode]
            off = np.where(obs & self.level_watch, (self.level - b["centre"]) / b["scale"], np.nan)
            out["level_offset"] = off
            out["drifted"] = bool(np.nanmax(np.abs(off)) > self.drift_k) if np.isfinite(off).any() else False

        out.update({"phase": phase, "z_pred": z_pred, "innovation": np.where(obs, e, np.nan),
                    "mahalanobis_sq": d2, "contributions": contrib, "gate_threshold": gate, "gated": gated,
                    "regime_shift": regime, "shifted": self.mode is None, "mode": self._mode_name(),
                    "parameter_drift": drift, "inflation": infl})
        return out

    def _mode_name(self):
        return None if self.mode is None else self.baselines[self.mode]["name"]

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


VERDICTS = ("INVALID_INPUT", "INIT", "WARMUP", "RECOVERED", "MODE_CHANGE", "REGIME_SHIFT", "CRITICAL_ANOMALY",
            "SHIFTED", "BASELINE_DRIFT", "WARNING_DRIFT", "ADAPTING", "GOAL_MISSED", "OK")


class ExplainableAdvisor:
    """Holds the explicit goals and the alarm levels; turns one core output into a verdict and reasons.

    Two axes are always reported side by side, so neither hides the other:
      dynamics  OK / WARNING / CRITICAL: the innovation's d2 against chi-square quantiles for the
                observed dof (p_warn, p_crit);
      goal      MET / MISSED / NONE: MET iff every foundation that has a goal is within goal_tol sigma of
                it (max norm, so the per-foundation reasons and the axis can never disagree).
    One verdict, by this precedence: INVALID_INPUT, INIT, WARMUP, RECOVERED, MODE_CHANGE, REGIME_SHIFT,
    CRITICAL_ANOMALY, SHIFTED, BASELINE_DRIFT, WARNING_DRIFT, ADAPTING, GOAL_MISSED, OK.
      RECOVERED    the step fits the calibrated baseline again; its model is restored.
      MODE_CHANGE  the step fits another declared operating mode; that mode's model is in force.
      REGIME_SHIFT a persistent change no baseline explains; the working model re-anchors to follow it.
      SHIFTED      every later step until a baseline fits again: it is an alarm, never a new normal.
                   Only an operator's accept_regime makes a new baseline.
      BASELINE_DRIFT the smoothed level has moved more than drift_k sigma from the baseline in force,
                   slowly enough that the working model followed without surprise: also never normal."""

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

    def _away(self, core_out):
        c, d2b, obs = core_out["baseline_contributions"], core_out["baseline_mahalanobis_sq"], core_out["observed"]
        parts = []
        if c is not None and d2b:
            order = [i for i in np.argsort(-np.nan_to_num(c, nan=-np.inf)) if obs[i] and c[i] > 0][:self.top]
            parts = [f"{self.spec.names[i]} ({100 * c[i] / d2b:.0f}%)" for i in order]
        return (f"still away from every baseline (d2 {d2b:.0f} against the nearest"
                + (", mostly " + ", ".join(parts) if parts else "") + "); not accepted as normal")

    def thresholds(self, dof):
        return chi2_ppf(1.0 - self.p_warn, dof), chi2_ppf(1.0 - self.p_crit, dof)

    def evaluate(self, core_out):
        names = self.spec.names
        z, obs = core_out["z_state"], core_out["observed"]
        missing = [names[i] for i in range(self.dim) if not obs[i]]
        rep = {"verdict": None, "dynamics": None, "goal": "NONE", "mahalanobis_sq": None, "dof": core_out["dof"],
               "warn_threshold": None, "crit_threshold": None, "goal_error_max_sigma": None,
               "parameter_drift": round(core_out["parameter_drift"], 4), "missing": missing, "explanations": [],
               "leading": []}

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
            rep["leading"] = [names[i] for i in order]
            rep["explanations"] = [f"surprise: {names[i]} {core_out['innovation'][i]:+.2f} sigma against "
                                   f"prediction ({100 * c[i] / d2:.0f}% of d2)" for i in order] + rep["explanations"]
        mode = core_out.get("mode")
        if phase == "warmup":
            rep["verdict"] = "WARMUP"
        elif core_out.get("recovered"):
            rep["verdict"] = "RECOVERED"
            rep["explanations"].append(f"back within the calibrated baseline '{mode}'; its model is restored")
        elif core_out.get("mode_change"):
            rep["verdict"] = "MODE_CHANGE"
            rep["explanations"].append(f"fits the declared operating mode '{mode}'; that mode's model is in force")
        elif core_out["regime_shift"]:
            rep["verdict"] = "REGIME_SHIFT"
            rep["explanations"].append("persistent change that no baseline explains: the model follows it, "
                                       "but it is not accepted as normal")
        elif rep["dynamics"] == "CRITICAL":
            rep["verdict"] = "CRITICAL_ANOMALY"
            if core_out["gated"]:
                rep["explanations"].append("model not updated in this step (gate)")
        elif core_out.get("shifted"):
            rep["verdict"] = "SHIFTED"
            rep["explanations"].append(self._away(core_out))
        elif core_out.get("drifted"):
            rep["verdict"] = "BASELINE_DRIFT"
            off = core_out["level_offset"]
            order = [i for i in np.argsort(-np.nan_to_num(np.abs(off), nan=-1.0)) if obs[i] and np.isfinite(off[i])
                     and abs(off[i]) > 1.0][:self.top]
            rep["leading"] = [names[i] for i in order]
            rep["explanations"].append(f"level drifted from baseline '{mode}': " + ", ".join(
                f"{names[i]} {off[i]:+.1f} sigma" for i in order) + " (smoothed); the model followed it slowly, "
                "but it is not accepted as normal")
        elif rep["dynamics"] == "WARNING":
            rep["verdict"] = "WARNING_DRIFT"
        elif phase == "relearn":
            rep["verdict"] = "ADAPTING"
        elif rep["goal"] == "MISSED":
            rep["verdict"] = "GOAL_MISSED"
        else:
            rep["verdict"] = "OK"
        if core_out.get("baseline_mahalanobis_sq") is not None:
            rep["baseline_mahalanobis_sq"] = round(core_out["baseline_mahalanobis_sq"], 2)
        rep["mode"] = mode
        return rep


# --------------------------------------------------------------------------------------------- calibration

def calibrate(x_raw, names, abs_floors, forgetting=0.95, rel_floor=0.05, ridge=10.0, a_prior=0.5, shrink=0.2,
              s_floor=1e-2, p_bounds=(1e-3, 10.0), spec=None):
    """From a (T, n) array of calibration steps (NaN = missing): robust centre and scale, A by ridge
    regression towards a_prior * I, S from the in-sample residuals (shrunk towards its diagonal) and P at
    the steady state of RLS with this forgetting factor. Returns (spec, A0, P0, S0, info). With spec, the
    centre and scale are not estimated but taken from it (a further operating mode in the same units).
    rel_floor may be one value or one per quantity."""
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
    tol = np.maximum.reduce([1.4826 * mad, np.asarray(rel_floor, dtype=np.float64) * np.abs(med),
                             np.asarray(abs_floors, dtype=np.float64)])
    if spec is None:
        spec = FoundationSpec(med, tol, tuple(names))
    elif tuple(spec.names) != tuple(names):
        raise ValueError("the operating mode has other quantities than the baseline")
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
    # The level a slow-drift watch compares with: mean and spread of the calibration's normalised values
    # (not median and MAD: a quantity that alternates between two values has MAD 0 but a real spread).
    with np.errstate(all="ignore"):
        seen = np.isfinite(z).sum(axis=0)
        centre = np.where(seen > 0, np.nanmean(np.where(np.isfinite(z), z, np.nan), axis=0), 0.0)
        spread = np.where(seen > 1, np.nanstd(np.where(np.isfinite(z), z, np.nan), axis=0), 0.0)
    info = {"steps": int(x.shape[0]), "never_observed": never,
            "level_centre_z": [round(float(c), 4) for c in centre],
            "level_scale_z": [round(float(max(1.0, v)), 4) for v in spread],
            "nominals": {nm: round(float(v), 6) for nm, v in zip(names, med)},
            "tolerances": {nm: round(float(v), 6) for nm, v in zip(names, tol)}}
    return spec, a, p, s, info


# --------------------------------------------------------------------------------------------- run features

FOUNDATIONS = (
    # key, Russian label (the original names), what is measured, unit, smallest scale in raw units
    ("physics", "Физика (энергия)", "PROXY: monitor core CPU time per offered frame (no energy is measured)",
     "us", 1.0),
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

ALARM = ("CRITICAL_ANOMALY", "REGIME_SHIFT", "SHIFTED", "BASELINE_DRIFT")

# Event types, by what they can say about the cause of a change.
NOT_ANOMALY = {"ACCEPT", "ALIGN_OK", "WINDOW_MEMBER", "SOURCE_RECOVERED", "CLOCK_DOMAIN_UNKNOWN", "BACKPRESSURE"}
WINDOW_OUTCOME = {"SKEW_EXCEEDED", "SKEW_UNCERTAIN", "ALIGN_INCOMPLETE", "WINDOW_ABORTED"}
INTEGRITY = {"DUPLICATE", "SEQ_AMBIGUOUS", "FUTURE_TIMESTAMP", "UNKNOWN_SOURCE", "INVALID_FRAME",
             "CLOCK_DOMAIN_MISMATCH"}


# --------------------------------------------------------------------------------------------- physical telemetry

def read_physical(path):
    """Measured physical telemetry beside a run: a CSV with a time column t_ns (the monitor's clock, as
    arrival_ns) or t_s (seconds from the run's first arrival), and numeric columns such as power_w,
    energy_j (a cumulative counter), temp_c. Empty cells are missing. Returns (time_kind, columns, rows)."""
    import csv
    with open(path, newline="", encoding="utf-8") as f:
        rows = list(csv.reader(f))
    if len(rows) < 3:
        raise ValueError(f"{path}: needs a header and at least two rows")
    head = [h.strip() for h in rows[0]]
    kind = "t_ns" if "t_ns" in head else "t_s" if "t_s" in head else None
    if kind is None or len(set(head)) != len(head):
        raise ValueError(f"{path}: needs a t_ns or t_s column and unique column names")
    cols = [h for h in head if h != kind]
    if not cols:
        raise ValueError(f"{path}: no measured column")
    ti = head.index(kind)
    out, last = [], -math.inf
    for n, r in enumerate(rows[1:], 2):
        if len(r) != len(head):
            raise ValueError(f"{path}: line {n} has {len(r)} fields, not {len(head)}")
        try:
            t = float(r[ti])
            vals = {h: (float(v) if v.strip() else math.nan) for h, v in zip(head, r) if h != kind}
        except ValueError:
            raise ValueError(f"{path}: line {n}: not a number") from None
        if not math.isfinite(t) or t < last or any(math.isinf(v) for v in vals.values()):
            raise ValueError(f"{path}: line {n}: time must be finite and non-decreasing, values finite or empty")
        last = t
        out.append((t, vals))
    return kind, cols, out


def physical_features(phys, t0, bin_ns, nb):
    """Per bin: mean of each column; the maximum of temperature columns (temp*); for energy_j, the mean
    power from the counter's increase. Returns {column: array}."""
    kind, cols, rows = phys
    per = {c: [[] for _ in range(nb)] for c in cols}
    for t, vals in rows:
        tn = int(t) if kind == "t_ns" else t0 + int(round(t * 1e9))
        i = (tn - t0) // bin_ns
        if 0 <= i < nb:
            for c, v in vals.items():
                if math.isfinite(v):
                    per[c][i].append((tn, v))
    feats = {}
    for c in cols:
        col = np.full(nb, np.nan)
        for i, xs in enumerate(per[c]):
            if c == "energy_j":
                if len(xs) >= 2 and xs[-1][0] > xs[0][0]:
                    col[i] = (xs[-1][1] - xs[0][1]) / ((xs[-1][0] - xs[0][0]) / 1e9)
            elif xs:
                col[i] = max(v for _, v in xs) if c.startswith("temp") else float(np.mean([v for _, v in xs]))
        feats["power_from_energy_w" if c == "energy_j" else c] = col
    return feats


def build_quantities(feats, phys=None):
    """The quantity vector: the seven foundations, and with measured telemetry the physics foundation
    becomes measured power (power_w, else the power from energy_j), the CPU proxy moves to 'compute', and
    every other measured column is added as 'phys:<name>'."""
    x = feats["X"]
    names, floors, rel = list(NAMES), list(ABS_FLOORS), [0.05] * len(NAMES)
    labels = {k: m for k, _, m, _, _ in FOUNDATIONS}
    if phys is None:
        return x, names, floors, rel, labels, "proxy: monitor core CPU time per frame (no energy is measured)"
    cols = physical_features(phys, feats["t0_ns"], feats["bin_ns"], feats["bins"])
    power = "power_w" if "power_w" in cols else "power_from_energy_w" if "power_from_energy_w" in cols else None
    extra, source = [], "proxy: monitor core CPU time per frame (no power column in the telemetry)"
    if power:
        i = NAMES.index("physics")
        cpu = x[:, i].copy()
        x = x.copy()
        x[:, i] = cols[power]
        floors[i], rel[i] = 1e-3, 0.01
        labels["physics"] = f"measured mean power, W ({power})"
        extra.append(("compute", cpu, 1.0, 0.05, "monitor core CPU time per offered frame, us"))
        source = f"measured: {power}"
    for c, v in cols.items():
        if c != power:
            extra.append((f"phys:{c}", v, 1e-6, 0.01, f"measured {c}" + (" (bin maximum)" if c.startswith("temp") else "")))
    for name, col, fl, rf, label in extra:
        x = np.hstack([x, col[:, None]])
        names.append(name)
        floors.append(fl)
        rel.append(rf)
        labels[name] = label
    return x, names, floors, rel, labels, source


def quantity_floors(names, floors, cal_x, bin_ns):
    """floors_for (the Poisson rule for the frame rate) applied to a vector that may have extra quantities."""
    base = floors_for(cal_x[:, :len(NAMES)], bin_ns)
    sig = NAMES.index("signal")
    return [base[sig] if i == sig else floors[i] for i in range(len(names))]


# --------------------------------------------------------------------------------------------- calibration guard

def calibration_check(feats, lo, hi, run, label, stationarity=None):
    """Refuses to calibrate on a damaged state: in bins [lo, hi) no FAIL or INDETERMINATE window, no BUSY
    attempt (accepted share below 1), no data-integrity event; and, when given, a stationarity result (the
    second half of the calibration run analysed against its first half: no incident). Returns a list of
    reasons (empty = clean)."""
    reasons = []
    bad = Counter()
    for i in range(lo, hi):
        for v in ("FAIL", "INDETERMINATE"):
            bad[v] += feats["verdicts"][i].get(v, 0)
    if bad["FAIL"] or bad["INDETERMINATE"]:
        reasons.append(f"{label}: {bad['FAIL']} FAIL and {bad['INDETERMINATE']} INDETERMINATE windows")
    tech = feats["X"][lo:hi, NAMES.index("technology")]
    busy = int(np.sum(np.isfinite(tech) & (tech < 1.0)))
    if busy:
        reasons.append(f"{label}: {busy} bins with refused frames (BUSY or rejected)")
    t0, b = feats["t0_ns"], feats["bin_ns"]
    integ = Counter(e["event_type"] for e in run["events"]
                    if e["event_type"] in INTEGRITY and lo <= (e["arrival_ns"] - t0) // b < hi)
    if integ:
        reasons.append(f"{label}: data-integrity events " + ", ".join(f"{k} {v}" for k, v in sorted(integ.items())))
    if stationarity:
        reasons.append(f"{label}: not stationary, {stationarity}")
    return reasons


# --------------------------------------------------------------------------------------------- cause hypotheses

def _span_events(run, t0, bin_ns, lo, hi):
    return [e for e in run["events"] if lo <= (e["arrival_ns"] - t0) // bin_ns <= hi]


def attribution(run, feats, lo, hi, ages):
    """Which sources the evidence in bins [lo, hi] points at: per source, the number of bins with an
    anomaly event of that source (so a flood of one event type counts once per bin), and, for a source
    whose age moved (age_shifts), every bin of the span. A FAIL window alone does not name a source: when
    the reference's clock is wrong, its members are selected around the wrong time and look like the
    outliers. Also returns the data-integrity events."""
    sources = run["config"][0]
    name = lambda sid: sources.get(sid, {}).get("name", f"source {sid}")  # noqa: E731
    t0, b = feats["t0_ns"], feats["bin_ns"]
    seen, integ = set(), Counter()
    for e in _span_events(run, t0, b, lo, hi):
        t = e["event_type"]
        if t in INTEGRITY:
            integ[t] += 1
        if t in NOT_ANOMALY or t in WINDOW_OUTCOME or not e["source_id"]:
            continue
        seen.add((e["source_id"], (e["arrival_ns"] - t0) // b))
    weight = Counter()
    for sid, _ in seen:
        weight[name(sid)] += 1.0
    for src in ages:
        weight[src] += float(hi - lo + 1)
    return weight, integ


def age_shifts(run, feats, lo, hi, calm_bins):
    """Per source with a max_age: did its median age in bins [lo, hi] move away from its median in the calm
    bins (verdict OK) by more than max(3 robust sigma, 5 % of max_age)? Returns {source: signed shift ns}."""
    sources = run["config"][0]
    t0, b = feats["t0_ns"], feats["bin_ns"]
    calm = set(calm_bins)
    inside, outside = {}, {}
    for e in run["events"]:
        if e["event_type"] != "ACCEPT" or e["age_ns"] is None:
            continue
        i = (e["arrival_ns"] - t0) // b
        if lo <= i <= hi:
            inside.setdefault(e["source_id"], []).append(e["age_ns"])
        elif i in calm:
            outside.setdefault(e["source_id"], []).append(e["age_ns"])
    out = {}
    for sid, xs in inside.items():
        ref = outside.get(sid)
        s = sources.get(sid, {})
        if not ref or len(ref) < 5 or not s.get("max_age"):
            continue
        med = float(np.median(ref))
        mad = float(np.median(np.abs(np.asarray(ref) - med)))
        shift = float(np.median(xs)) - med
        if abs(shift) > max(3 * 1.4826 * mad, 0.05 * ar.parse_duration(s["max_age"].strip())):
            out[s.get("name", str(sid))] = shift
    return out


def onset(steps_by_bin, spec, lo, hi, who, look=20, since=-1):
    """Abrupt or gradual: the leading quantity's normalised value over up to `look` calm bins before the
    incident and up to `look` bins into it, fitted twice: as a step at the onset, and as a ramp (flat, then
    a straight rise from some bin at or before the onset). GRADUAL if the ramp leaves less than half the
    step's squared error and began at least 3 bins before the alarm (it built up while still called
    normal); FAST_RAMP if it fits as well but began at the alarm (a backlog or a silent source's growing
    age looks like this); ABRUPT otherwise; UNKNOWN with fewer than 4 bins before or 3 inside."""
    if who not in spec.names:
        return "UNKNOWN", "no leading quantity"
    i = spec.names.index(who)
    pre, post = [], []
    for k in range(max(lo - look, since + 1), min(hi, lo + look - 1) + 1):
        st = steps_by_bin.get(k)
        if not st or st["values"].get(who) is None:
            continue
        y = (st["values"][who] - spec.nominals[i]) / spec.tolerances[i]
        if k >= lo:
            post.append((k, y))
        elif st["verdict"] not in ALARM:
            pre.append((k, y))
    if len(pre) < 4 or len(post) < 3:
        return "UNKNOWN", (f"{len(pre)} calm bins before the onset and {len(post)} inside"
                           + (" (an earlier incident is close)" if since >= 0 and len(pre) < 4 else ""))
    t = np.array([p[0] for p in pre + post], float)
    y = np.array([p[1] for p in pre + post], float)
    inside = t >= lo
    jump = float(y[inside].mean() - y[~inside].mean())
    sse_step = float(np.sum((y[~inside] - y[~inside].mean()) ** 2) + np.sum((y[inside] - y[inside].mean()) ** 2))
    sse_ramp, start = math.inf, None
    for b in t[t <= lo]:                                   # the ramp may begin before the alarm
        design = np.column_stack([np.ones_like(t), np.maximum(0.0, t - b)])
        coef, *_ = np.linalg.lstsq(design, y, rcond=None)
        sse = float(np.sum((y - design @ coef) ** 2))
        if sse < sse_ramp:
            sse_ramp, start = sse, b
    ratio = sse_ramp / sse_step if sse_step > 0 else math.inf
    t_start = steps_by_bin[int(start)]["t_s"] if int(start) in steps_by_bin else None
    since_s = f" from {t_start:.2f} s" if t_start is not None else ""
    if ratio < 0.5 and start <= lo - 3:
        return "GRADUAL", (f"{who} moved {jump:+.1f} sigma along a ramp{since_s}, {int(lo - start)} bins before the "
                           f"alarm: a ramp fits {1 / ratio:.1f}x better than a step")
    if ratio < 0.5:
        return "FAST_RAMP", (f"{who} moved {jump:+.1f} sigma along a ramp that starts at the alarm{since_s}: "
                             f"a ramp fits {1 / ratio:.1f}x better than a step, but nothing built up before it")
    return "ABRUPT", (f"{who} jumped {jump:+.1f} sigma at the onset: a step fits "
                      + (f"{ratio:.1f}x better than a ramp" if math.isfinite(ratio) else "exactly"))


def moved(steps_by_bin, spec, lo, hi, sigma=3.0):
    """Quantities whose median over bins [lo, hi] is more than `sigma` from the calibrated centre."""
    out = {}
    for i, nm in enumerate(spec.names):
        v = [steps_by_bin[k]["values"][nm] for k in range(lo, hi + 1)
             if k in steps_by_bin and steps_by_bin[k]["values"].get(nm) is not None]
        if v:
            zs = (float(np.median(v)) - spec.nominals[i]) / spec.tolerances[i]
            if abs(zs) > sigma:
                out[nm] = round(float(zs), 1)
    return out


def hypotheses(run, feats, inc, steps_by_bin, spec, calm_bins, modes_declared, since=-1):
    """Six candidate explanations of an incident, each CONSISTENT, NOT_SUPPORTED or UNKNOWN with the
    evidence behind it, from its acute phase (up to its last CRITICAL_ANOMALY or REGIME_SHIFT bin). None is
    ever reported as the cause."""
    lo = inc["_first"]
    hi = max((k for k in range(lo, inc["_last"] + 1) if steps_by_bin.get(k, {}).get("verdict")
              in ("CRITICAL_ANOMALY", "REGIME_SHIFT")), default=inc["_last"])
    who = inc["_who"].most_common(1)[0][0] if inc["_who"] else None
    kind, why = onset(steps_by_bin, spec, lo, inc["_last"], who, since=since)
    away = moved(steps_by_bin, spec, lo, hi)
    ages = age_shifts(run, feats, lo, hi, calm_bins)
    weight, integ = attribution(run, feats, lo, hi, ages)
    arb = Counter()
    for i in range(lo, hi + 1):
        arb.update(feats["verdicts"][i])
    tech = feats["X"][lo:hi + 1, NAMES.index("technology")]
    busy = bool(np.any(np.isfinite(tech) & (tech < 1.0)))
    physical_env = [q for q in away if q.startswith("phys:temp")]
    out = []

    def h(name, status, evidence):
        out.append({"hypothesis": name, "status": status, "evidence": evidence})

    if modes_declared:
        h("operating mode change", "NOT_SUPPORTED", f"no declared mode ({', '.join(modes_declared)}) fits these bins")
    else:
        h("operating mode change", "UNKNOWN", "no other operating mode was declared (--operating-mode RUN)")
    h("gradual drift or ageing", "CONSISTENT" if kind == "GRADUAL" else
      "NOT_SUPPORTED" if kind in ("ABRUPT", "FAST_RAMP") else "UNKNOWN",
      why + ("; a run of seconds cannot show ageing over hours" if kind in ("GRADUAL", "UNKNOWN") else ""))
    effects = []
    if arb.get("FAIL") or arb.get("INDETERMINATE"):
        effects.append(f"{arb.get('FAIL', 0)} FAIL / {arb.get('INDETERMINATE', 0)} INDETERMINATE windows")
    if busy:
        effects.append("refused frames (BUSY)")
    onset_word = {"ABRUPT": "abrupt", "GRADUAL": "gradual", "FAST_RAMP": "a fast ramp"}.get(kind, "onset unclear")
    h("fault in the monitored system or its transport", "CONSISTENT" if effects else "UNKNOWN",
      (f"{onset_word}, with " + " and ".join(effects)) if effects else
      "no contract consequence (FAIL, INDETERMINATE or BUSY) in these bins")
    h("data corruption", "CONSISTENT" if integ else "NOT_SUPPORTED",
      ("integrity events " + ", ".join(f"{k} {v}" for k, v in sorted(integ.items()))) if integ else
      "no duplicate, ambiguous, future-stamped, unknown-source or invalid frame in these bins; "
      "the run's files match their SHA-256 manifest")
    total = sum(weight.values())
    if total:
        top, share = weight.most_common(1)[0][0], weight.most_common(1)[0][1] / total
        shares = ", ".join(f"{k} {100 * v / total:.0f}%" for k, v in weight.most_common(4))
        h("error of one sensor or its link", "CONSISTENT" if share >= 0.7 else "NOT_SUPPORTED",
          (f"the evidence points at {top} ({shares})" if share >= 0.7 else f"the evidence is spread: {shares}"))
    else:
        measured = [q for q in away if q.startswith("phys:") or (q == "physics" and "compute" in spec.names)]
        if len(away) == 1 and measured:
            h("error of one sensor or its link", "CONSISTENT",
              f"only measured {measured[0]} moved ({away[measured[0]]:+.1f} sigma); every other quantity stayed "
              "within 3 sigma, while a real change of load or heat usually shows in more than one channel")
        elif measured:
            h("error of one sensor or its link", "NOT_SUPPORTED",
              "moved together: " + ", ".join(f"{k} {v:+.1f} sigma" for k, v in away.items()))
        else:
            h("error of one sensor or its link", "UNKNOWN", "no source-level anomaly and no source's age moved")
    same = [k for k, v in ages.items() if v > 0], [k for k, v in ages.items() if v < 0]
    common = max(same, key=len)
    powers = [q for q in (("physics",) if "compute" in spec.names else ()) + ("phys:power_from_energy_w",)
              if q in spec.names]
    if physical_env and kind == "ABRUPT" and who in physical_env and not any(q in away for q in powers):
        h("change of the environment", "NOT_SUPPORTED",
          f"measured {who} jumped within a bin while power stayed within 3 sigma: hardware temperature has "
          "thermal inertia, so a jump like this points at the sensor or its link rather than at the surroundings")
    elif physical_env:
        h("change of the environment", "CONSISTENT",
          "measured " + ", ".join(f"{q} {away[q]:+.1f} sigma" for q in physical_env) + " moved")
    elif len(common) >= 2:
        h("change of the environment", "CONSISTENT",
          "age moved the same way for " + ", ".join(f"{k} ({ages[k] / 1e6:+.1f} ms)" for k in common))
    elif ages:
        h("change of the environment", "NOT_SUPPORTED",
          "age moved for one source only: " + ", ".join(f"{k} ({v / 1e6:+.1f} ms)" for k, v in ages.items()))
    else:
        temps = [q for q in spec.names if q.startswith("phys:temp")]
        h("change of the environment", "UNKNOWN", "no source's age moved and " +
          (f"measured {', '.join(temps)} stayed within 3 sigma" if temps else "no environment quantity is measured"))
    return out


# --------------------------------------------------------------------------------------------- analysis

def _phases(steps, lo, hi, bin_ns):
    """The incident's verdicts as runs: acute (CRITICAL_ANOMALY, REGIME_SHIFT), shifted, drift
    (BASELINE_DRIFT), calm gaps."""
    out = []
    for st in steps:
        if lo <= st["bin"] <= hi:
            ph = ("acute" if st["verdict"] in ("CRITICAL_ANOMALY", "REGIME_SHIFT") else
                  "shifted" if st["verdict"] == "SHIFTED" else "drift" if st["verdict"] == "BASELINE_DRIFT" else "calm")
            if out and out[-1]["phase"] == ph:
                out[-1]["end_s"] = round((st["bin"] + 1) * bin_ns / 1e9, 3)
            else:
                out.append({"phase": ph, "start_s": st["t_s"], "end_s": round((st["bin"] + 1) * bin_ns / 1e9, 3)})
    return out


def _away_summary(steps, lo, hi, spec):
    """For the SHIFTED and BASELINE_DRIFT bins of an incident: each quantity's median there against the calibrated centre,
    listed when more than 3 sigma away. This is the lasting difference that was not accepted as normal."""
    rows = [st for st in steps if lo <= st["bin"] <= hi and st["verdict"] in ("SHIFTED", "BASELINE_DRIFT")]
    out = []
    for i, nm in enumerate(spec.names):
        v = [st["values"][nm] for st in rows if st["values"].get(nm) is not None]
        if v:
            med = float(np.median(v))
            zs = (med - spec.nominals[i]) / spec.tolerances[i]
            if abs(zs) > 3:
                out.append({"quantity": nm, "baseline": round(float(spec.nominals[i]), 6), "shifted_median": round(med, 6),
                            "sigma": round(float(zs), 1)})
    return sorted(out, key=lambda r: -abs(r["sigma"]))


def level_watch(names):
    """Which levels are watched for slow drift: all but the CPU-time proxy, whose level depends on the
    emulator host's load and caches (on the committed QEMU runs its median moves by up to half its range
    between and within normal runs). Its dynamics are still modelled."""
    proxy = "compute" if "compute" in names else "physics"
    return [nm != proxy for nm in names]


def _stationarity(x, names, floors, rel, bin_ns, forgetting, min_bins):
    """The second half of a calibration series analysed against a model calibrated on its first half."""
    half = len(x) // 2
    if half < 10:
        return None
    spec, a0, p0, s0, info = calibrate(x[:half], names, floors, forgetting=forgetting, rel_floor=rel)
    ra = max(5, int(round(2e9 / bin_ns)))
    core = AdaptiveCore(spec, forgetting, A0=a0, P0=p0, S0=s0, regime_after=ra, relearn=ra,
                        level_watch=level_watch(names), level=(info["level_centre_z"], info["level_scale_z"]))
    adv = ExplainableAdvisor(spec)
    run_len = best = 0
    for row in x[half:]:
        v = adv.evaluate(core.step(row))["verdict"]
        run_len = run_len + 1 if v in ALARM else 0
        best = max(best, run_len)
    return f"{best} consecutive alarm bins in its second half against its first" if best >= min_bins else None


def analyse(run, cal_run=None, bin_ns=None, warmup=15, regime_after=None, goals=None, forgetting=0.95,
            goal_tol=1.5, min_bins=2, physical=None, cal_physical=None, modes=(), accept_at=(),
            allow_unclean=False):
    """modes: [(run, physical or None)] further normal runs, one per declared operating mode.
    accept_at: times (s) at which an operator accepts the regime in force as a new baseline."""
    feats = run_features(run, bin_ns)
    nb, bin_ns = feats["bins"], feats["bin_ns"]
    x, names, floors, rel, labels, physics_source = build_quantities(feats, physical)
    refusals = []
    if cal_run is not None:
        if physical is not None and cal_physical is None:
            raise ValueError("the run has measured telemetry: give the calibration run's too (--calibration-physical)")
        cf = run_features(cal_run, bin_ns)
        cal, cnames, _, _, _, _ = build_quantities(cf, cal_physical)
        if cnames != names:
            raise ValueError("the calibration run's telemetry has other columns")
        start, cal_label = 0, f"run {cal_run['receipt']['run_id']} ({len(cal)} bins)"
        fl = quantity_floors(names, floors, cal, bin_ns)
        refusals += calibration_check(cf, 0, cf["bins"], cal_run, f"calibration run {cal_run['receipt']['run_id']}",
                                      _stationarity(cal, names, fl, rel, bin_ns, forgetting, min_bins))
    else:
        if nb < warmup + 3:
            raise ValueError(f"{nb} bins: too short to calibrate on {warmup} warm-up bins; use --calibration")
        cal, start, cal_label = x[:warmup], warmup, f"self: the first {warmup} bins of this run (weaker)"
        fl = quantity_floors(names, floors, cal, bin_ns)
        refusals += calibration_check(feats, 0, warmup, run, f"warm-up bins 0-{warmup - 1}")
    spec, a0, p0, s0, info = calibrate(cal, names, fl, forgetting=forgetting, rel_floor=rel)
    if regime_after is None:
        regime_after = max(5, int(round(2e9 / bin_ns)))      # 2 s of persistent change
    core = AdaptiveCore(spec, forgetting, A0=a0, P0=p0, S0=s0, warmup=0, regime_after=regime_after,
                        relearn=regime_after, name="calibrated baseline", level_watch=level_watch(names),
                        level=(info["level_centre_z"], info["level_scale_z"]))
    mode_names = []
    for mrun, mphys in modes:
        if source_signature(mrun) != source_signature(run):
            raise ValueError(f"operating mode run {mrun['receipt']['run_id']} has other sources")
        mf = run_features(mrun, bin_ns)
        mx, mnames, _, _, _, _ = build_quantities(mf, mphys)
        if mnames != names:
            raise ValueError(f"operating mode run {mrun['receipt']['run_id']} has other quantities")
        mid = mrun["receipt"]["run_id"]
        refusals += calibration_check(mf, 0, mf["bins"], mrun, f"operating mode {mid}")
        _, ma, mp, ms, minfo = calibrate(mx, names, fl, forgetting=forgetting, rel_floor=rel, spec=spec)
        core.add_baseline(f"mode {mid}", ma, mp, ms, (minfo["level_centre_z"], minfo["level_scale_z"]))
        mode_names.append(mid)
    calibration_status = "CLEAN" if not refusals else "FORCED" if allow_unclean else "REFUSED"
    if calibration_status == "REFUSED":
        raise ValueError("calibration on a damaged state refused (--allow-unclean-calibration to force): "
                         + "; ".join(refusals))

    target = np.full(len(names), np.nan)
    target[names.index("technology")] = 1.0                    # every offered frame accepted
    target[names.index("algorithm")] = 1.0                     # every window decided
    for k, v in (goals or {}).items():
        if k not in names:
            raise ValueError(f"unknown foundation {k!r}; one of {', '.join(names)}")
        target[names.index(k)] = v
    adv = ExplainableAdvisor(spec, target, goal_tolerance_z=goal_tol)

    pending = sorted(float(t) for t in accept_at)
    accepted = []
    steps = []
    for i in range(start, nb):
        t_s = round(i * bin_ns / 1e9, 3)
        note = None
        while pending and pending[0] <= t_s:
            t = pending.pop(0)
            if core.mode is None:
                core.accept_regime(f"accepted at {t:g} s")
                accepted.append({"requested_s": t, "bin_s": t_s, "baseline": f"accepted at {t:g} s"})
                note = f"operator accepted the regime in force as baseline 'accepted at {t:g} s'"
            else:
                accepted.append({"requested_s": t, "bin_s": t_s, "baseline": None,
                                 "note": "no shifted regime at that time: nothing accepted"})
        rep = adv.evaluate(core.step(x[i]))
        if note:
            rep["explanations"].append(note)
        rep["bin"] = i
        rep["t_s"] = t_s
        rep["arbiter"] = dict(feats["verdicts"][i])
        rep["values"] = {nm: (None if not np.isfinite(v) else round(float(v), 6)) for nm, v in zip(names, x[i])}
        steps.append(rep)

    counts = Counter(s["verdict"] for s in steps)
    incidents = []
    for s in steps:
        if s["verdict"] not in ALARM:
            continue
        if incidents and s["bin"] - incidents[-1]["_last"] <= 3:          # up to two calm bins between
            inc = incidents[-1]
        else:
            inc = {"_first": s["bin"], "_last": s["bin"], "_d2": 0.0, "_who": Counter(), "_verdicts": Counter()}
            incidents.append(inc)
        inc["_last"] = s["bin"]
        inc["_d2"] = max(inc["_d2"], s["mahalanobis_sq"] or 0.0)
        inc["_verdicts"][s["verdict"]] += 1
        for q in s["leading"]:
            inc["_who"][q] += 1
    by_bin = {s["bin"]: s for s in steps}
    calm = [s["bin"] for s in steps if s["verdict"] == "OK"]
    out_inc, isolated = [], []
    prev_end = -1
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
        end = next((st for st in steps if hi < st["bin"] < nxt and st["verdict"] in ("RECOVERED", "MODE_CHANGE")), None)
        faults = [f"{f['type']} {f['source']}" for f in feats["faults"]
                  if f["start_s"] - bin_ns / 1e9 <= t_hi and f["end_s"] + 1.0 >= t_lo]
        decided_bad = arb.get("FAIL", 0) + arb.get("INDETERMINATE", 0)
        out_inc.append({
            "start_s": round(t_lo, 3), "end_s": round(t_hi, 3), "bins": hi - lo + 1,
            "verdicts": dict(inc["_verdicts"]), "peak_mahalanobis_sq": round(inc["_d2"], 1),
            "foundations": [k for k, _ in inc["_who"].most_common(3)],
            "arbiter_windows": dict(arb),
            "recovered_s": end["t_s"] if end and end["verdict"] == "RECOVERED" else None,
            "ended_in_mode": end["mode"] if end and end["verdict"] == "MODE_CHANGE" else None,
            "open_at_end_of_run": hi == nb - 1 and end is None,
            "arbiter_relation": ("FAIL or INDETERMINATE windows in the same span" if decided_bad else
                                 "every window in this span is PASS: the change is outside the verdicts"),
            "phases": _phases(steps, lo, hi, bin_ns),
            "away_from_baseline": _away_summary(steps, lo, hi, spec),
            "hypotheses": hypotheses(run, feats, inc, by_bin, spec, calm, mode_names, since=prev_end),
            "injected_faults_nearby": faults})
        prev_end = hi

    first_alarm = out_inc[0]["start_s"] if out_inc else None
    first_bad = next((round(i * bin_ns / 1e9, 3) for i in range(start, nb)
                      if feats["verdicts"][i].get("FAIL") or feats["verdicts"][i].get("INDETERMINATE")), None)
    found = {k for k, _, _, _, _ in FOUNDATIONS}
    return {
        "schema": SCHEMA, "experimental": True,
        "note": ("Advisory, offline: an adaptive state model over run-level quantities. "
                 "Window verdicts are unaffected and the arbiter never reads this."),
        "run": run["receipt"]["run_id"], "receipt_sha256": run["receipt"]["sha256"],
        "calibration": cal_label, "calibration_detail": info,
        "calibration_check": {"status": calibration_status, "reasons": refusals},
        "operating_modes": mode_names, "accepted_regimes": accepted,
        "physics_source": physics_source,
        "bin_ns": bin_ns, "bins_analysed": len(steps), "forgetting": forgetting,
        "regime_after_bins": regime_after, "incident_min_bins": min_bins, "goal_tolerance_sigma": goal_tol,
        "goals": {nm: float(v) for nm, v in zip(names, target) if np.isfinite(v)},
        "quantities": [{"key": nm, "label_ru": next((ru for k, ru, _, _, _ in FOUNDATIONS if k == nm), None),
                        "metric": labels[nm], "foundation": nm in found} for nm in names],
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
    ap.add_argument("--operating-mode", action="append", default=[], metavar="RUN",
                    help="a normal run of another declared operating mode (repeatable)")
    ap.add_argument("--physical", help="measured telemetry CSV for RUN (t_ns or t_s, power_w, energy_j, temp_c, ...)")
    ap.add_argument("--calibration-physical", help="the same telemetry for the calibration run")
    ap.add_argument("--accept-regime-at", action="append", type=float, default=[], metavar="SECONDS",
                    help="operator decision: accept the shifted regime in force at that time as a new baseline")
    ap.add_argument("--allow-unclean-calibration", action="store_true",
                    help="calibrate even when the calibration bins show FAIL, INDETERMINATE, BUSY or integrity events")
    ap.add_argument("--bin", help="bin width, e.g. 100ms (default: the longest reference period)")
    ap.add_argument("--warmup", type=int, default=15, help="self-calibration bins without --calibration")
    ap.add_argument("--min-bins", type=int, default=2, help="alarm bins that make an incident (default 2)")
    ap.add_argument("--regime-after", type=int, help="gated bins before a change is a regime of its own (default 2 s)")
    ap.add_argument("--goal", action="append", type=_goal_arg, default=[], help="NAME=VALUE in raw units")
    ap.add_argument("--json")
    ap.add_argument("--steps", action="store_true", help="print every non-OK bin")
    a = ap.parse_args()
    try:
        run = ar.load_run(a.run_dir, a.mode)
        cal = ar.load_run(a.calibration, a.mode) if a.calibration else None
        if cal is not None and source_signature(cal) != source_signature(run):
            raise ar.StrictError("the calibration run has other sources")
        if a.calibration_physical and not a.calibration:
            raise ValueError("--calibration-physical needs --calibration")
        if a.operating_mode and a.physical:
            raise ValueError("--operating-mode with --physical is not supported yet")
        modes = [(ar.load_run(m, a.mode), None) for m in a.operating_mode]
        bin_ns = ar.parse_duration(a.bin) if a.bin else None
        if a.warmup < 10 or a.min_bins < 1:
            raise ValueError("--warmup must be >= 10 and --min-bins >= 1")
        res = analyse(run, cal, bin_ns, a.warmup, a.regime_after, dict(a.goal), min_bins=a.min_bins,
                      physical=read_physical(a.physical) if a.physical else None,
                      cal_physical=read_physical(a.calibration_physical) if a.calibration_physical else None,
                      modes=modes, accept_at=a.accept_regime_at, allow_unclean=a.allow_unclean_calibration)
    except (ar.StrictError, ValueError, OSError) as exc:
        print(f"log_advisor: REJECTED: {exc}", file=sys.stderr)
        return 2
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=1, ensure_ascii=False)
    print(f"{res['run']}: {res['bins_analysed']} bins of {res['bin_ns'] / 1e6:g} ms; calibration {res['calibration']}"
          f" [{res['calibration_check']['status']}]")
    for r in res["calibration_check"]["reasons"]:
        print(f"  calibration FORCED despite: {r}")
    print(f"  physics: {res['physics_source']}")
    if res["operating_modes"]:
        print("  declared operating modes: " + ", ".join(res["operating_modes"]))
    print("  " + ", ".join(f"{k} {res['verdict_counts'].get(k, 0)}" for k in VERDICTS if res["verdict_counts"].get(k)))
    for inc in res["incidents"]:
        end = (f"; back to baseline at {inc['recovered_s']:.2f} s" if inc["recovered_s"] is not None else
               f"; ended in {inc['ended_in_mode']}" if inc["ended_in_mode"] else
               "; still away from every baseline at the end of the run" if inc["open_at_end_of_run"] else "")
        print(f"  INCIDENT {inc['start_s']:.2f}-{inc['end_s']:.2f} s, peak d2 {inc['peak_mahalanobis_sq']}, "
              f"{'/'.join(inc['foundations']) or '-'}; arbiter {inc['arbiter_windows'] or 'no window'}{end}"
              + (f"; injected: {', '.join(inc['injected_faults_nearby'])}" if inc["injected_faults_nearby"] else ""))
        acute = [p for p in inc["phases"] if p["phase"] == "acute"]
        last = inc["phases"][-1]
        if last["phase"] in ("shifted", "drift"):
            word = "shifted" if last["phase"] == "shifted" else "slow drift away from the baseline"
            print("      " + (f"acute {acute[0]['start_s']:.2f}-{acute[-1]['end_s']:.2f} s, then " if acute else "")
                  + f"{word} from {last['start_s']:.2f} s" + (" to the end of the run" if inc["open_at_end_of_run"] else ""))
        if inc["away_from_baseline"]:
            print("      not accepted as normal: " + ", ".join(
                f"{r['quantity']} {r['shifted_median']:.4g} vs {r['baseline']:.4g} ({r['sigma']:+.0f} sigma)"
                for r in inc["away_from_baseline"][:3]))
        for h in inc["hypotheses"]:
            if h["status"] == "CONSISTENT":
                print(f"      consistent with {h['hypothesis']}: {h['evidence']}")
    if not res["incidents"]:
        print("  no incident")
    if res["isolated_alarms_s"]:
        print(f"  isolated one-bin alarms (not incidents): {len(res['isolated_alarms_s'])} at "
              + ", ".join(f"{t:.2f}" for t in res["isolated_alarms_s"]) + " s")
    for acc in res["accepted_regimes"]:
        print(f"  operator at {acc['requested_s']:g} s: " + (f"accepted '{acc['baseline']}' (bin {acc['bin_s']:g} s)"
                                                             if acc["baseline"] else acc["note"]))
    if a.steps:
        for s in res["steps"]:
            if s["verdict"] not in ("OK", "INIT"):
                print(f"   {s['t_s']:7.2f} s {s['verdict']:<16} d2 {s['mahalanobis_sq']}  " + "; ".join(s["explanations"]))
    print("Hypotheses are what the evidence is consistent with, never the cause. " + res["note"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
