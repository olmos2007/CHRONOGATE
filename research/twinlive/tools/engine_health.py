"""Offline synthetic engine diagnostics. No control outputs or aircraft limits."""
import math
from dataclasses import asdict, dataclass
from statistics import median


def finite(value):
    return type(value) in (float, int) and -1e100 < value < 1e100


@dataclass(frozen=True)
class Reference:
    """Reviewed coefficients for this simulator, never learned in the watch phase."""
    fuel_k: float = 2400.0
    egt_offset: float = 0.0
    revision: str = "synthetic-v1"

    def __post_init__(self):
        if (not finite(self.fuel_k) or not 2376 <= self.fuel_k <= 2424
                or not finite(self.egt_offset) or abs(self.egt_offset) > 3
                or not isinstance(self.revision, str) or not self.revision.strip()):
            raise ValueError("invalid synthetic reference")


def mad(values, center):
    return median(abs(v - center) for v in values)


def loss_pct(excess):
    return 100 * excess / (1 + excess)


@dataclass(frozen=True)
class Residual:
    t: float
    fuel: float
    thermal: float
    n1_from_fuel: float
    n1_from_egt: float
    n1_check: float | None


def classify(window, warning, both):
    """Test competing hypotheses on the SAME paired time interval.

    Under pure speed bias, inverse nominal fuel and EGT models recover the
    same speed correction. Under pure efficiency loss the two fractional
    excesses agree instead. Ambiguous fits must not produce a loss estimate.
    """
    result = dict(diagnosis="warning" if warning else "nominal",
                  estimated_loss_pct=None, loss_band_pct=None,
                  evidence="collecting", samples=len(window))
    if len(window) < 20 or not .80 <= window[-1].t - window[0].t <= 1.25:
        result.update(diagnosis="insufficient_evidence", evidence="coverage")
        return result
    f = [v.fuel for v in window]
    h = [v.thermal for v in window]
    a, b = median(f), median(h)
    df = median(v.n1_from_fuel for v in window)
    dh = median(v.n1_from_egt for v in window)
    checks = [v.n1_check for v in window if v.n1_check is not None]
    cross = median(checks) if len(checks) >= 16 else None
    sf, sh = mad(f, a), mad(h, b)
    result.update(evidence="paired", fuel_excess=a, thermal_excess=b,
                  fuel_mad=sf, thermal_mad=sh, n1_delta_fuel=df,
                  n1_delta_egt=dh, n1_delta_check=cross)

    def decision(label, reason):
        result.update(diagnosis=label, evidence=reason)
        return result

    if cross is not None and abs(cross) > .35:
        return decision("sensor_fault_suspected", "speed_reference_disagrees")
    if sf > .012 or sh > .015:
        return decision("insufficient_evidence", "unstable_residuals")
    speed_fit = df * dh > 0 and min(abs(df), abs(dh)) > .20 and abs(df - dh) <= .22 + min(.18, 20 * sh)
    efficiency_fit = abs(a - b) <= .008
    if speed_fit and cross is None:
        if efficiency_fit:
            return decision("insufficient_evidence", "competing_explanations")
        return decision("sensor_fault_suspected", "common_speed_bias")
    if abs(a - b) > .015:
        return decision("channel_disagreement", "fuel_high" if a > b else "egt_high")
    if min(a, b) < -.012:
        return decision("channel_disagreement", "negative_residual")
    if not efficiency_fit and max(a, b) > .01:
        return decision("insufficient_evidence", "weak_agreement")
    # Require persistent simultaneous support. Alternating spikes do not count.
    support = sum(x > .006 and y > .006 for x, y in zip(f, h))
    result["paired_support"] = support
    if both and min(a, b) > .010 and support >= 14 and efficiency_fit:
        excess = (a + b) / 2
        # Descriptive spread including a floor and channel mismatch, not a CI.
        spread = max(.002, 2 * sf, 2 * sh, abs(a - b) / 2)
        result.update(estimated_loss_pct=loss_pct(excess),
                      loss_band_pct=[loss_pct(max(0, excess - spread)), loss_pct(excess + spread)])
        return decision("consistent_with_degradation", "persistent_paired_excess")
    if warning:
        return decision("warning", "unconfirmed")
    return result


class Twin:
    """20 Hz synthetic engine. Limits below are for the supplied simulator only."""
    K_PRIOR, CAL_END_S = 2470.0, 10.0
    FF_DRIFT, FF_H, EGT_DRIFT, EGT_H = 0.01, 0.15, 3.0, 40.0
    PERIOD = 0.05
    MAX_GAP = 0.25

    def __init__(self, reference=None, *, alarm_limit=None):
        self.reference = Reference() if reference is None else reference
        if not isinstance(self.reference, Reference):
            raise TypeError("expected Reference")
        self.candidate_start = self.candidate_last = None
        self.candidate_count = 0
        self.cal_speed_checks = []
        self.k, self.egt_off = self.K_PRIOR, 0.0
        self.cal = []
        self.quality = {"state": "collecting"}
        self.prev = self.last_valid = self.last_time = None
        self.cus_ff = self.cus_egt = 0.0
        self.alarm_at = None
        if alarm_limit is not None and (type(alarm_limit) is not int or alarm_limit < 1):
            raise ValueError("invalid alarm history length")
        self.alarm_limit = alarm_limit
        self.alarms_evicted = 0
        self.alarms = []
        self.used = self.skipped = self.resets = 0
        self.reasons = {}
        self.confirmed_at = None
        self.residuals = []
        self.last_reason = None
        self.gap_open = False

    def advance_time(self, ts):
        """Expire evidence even if no valid measurement ever follows the gap."""
        self.last_time = ts
        if ts >= self.CAL_END_S and self.quality["state"] == "collecting":
            self.finish_calibration()
        if self.last_valid is None or self.gap_open or ts - self.last_valid <= self.MAX_GAP:
            return
        self.gap_open = True
        self.cus_ff = self.cus_egt = 0.0
        self.resets += 1
        self.residuals.clear()
        if self.alarms and self.alarms[-1][1] is None:
            self.alarms[-1][1] = self.last_valid

    def skip(self, reason):
        self.candidate_start = self.candidate_last = None
        self.candidate_count = 0
        self.last_reason = reason
        self.skipped += 1
        self.reasons[reason] = self.reasons.get(reason, 0) + 1
        return None

    def finish_calibration(self):

        def reject(reason):
            self.quality.update(state="rejected", reason=reason)

        if self.quality["state"] != "collecting":
            return
        self.quality["observations"] = len(self.cal)
        if len(self.cal) < 120:
            return reject("insufficient_observations")
        # Stable samples must span the calibration period. A rapid burst cannot substitute for coverage.
        stable = [r for r in self.cal if r[3]]
        self.quality["stable"] = len(stable)
        if len(stable) < 60:
            return reject("unstable_speed")
        k0, e0 = (median(r[i] for r in stable) for i in (1, 2))
        mad_k, mad_e = (median(abs(r[i] - c) for r in stable) for i, c in ((1, k0), (2, e0)))
        self.quality.update(fuel_mad=mad_k, egt_mad=mad_e)
        clean = [r for r in stable if abs(r[1] - k0) <= max(36, 5 * mad_k)
                 and abs(r[2] - e0) <= max(5, 5 * mad_e)]
        self.quality["inliers"] = len(clean)
        if len(clean) < 50 or len(clean) < .85 * len(stable):
            return reject("too_many_outliers")
        # Check drift *before* trimming: a sustained onset must not disappear as an outlier.
        early = [r for r in stable if r[0] < 4]
        late = [r for r in stable if r[0] >= 6]
        if min(len(early), len(late)) < 12 or clean[-1][0] - clean[0][0] < 6:
            return reject("insufficient_coverage")
        dk, de = (median(r[i] for r in late) - median(r[i] for r in early) for i in (1, 2))
        self.quality.update(fuel_shift=dk, egt_shift=de)
        if abs(dk) > 36 or abs(de) > 4:
            return reject("baseline_drift")
        if mad_k > 22 or mad_e > 2.5:
            return reject("noisy_baseline")
        k, e = (sum(r[i] for r in clean) / len(clean) for i in (1, 2))
        if not (2350 <= k <= 2450 and abs(e) <= 5):
            return reject("outside_healthy_envelope")
        # Validate held-out seconds against the other clean seconds. Report
        # worst block bias in coefficient units and degrees, not confidence.
        errors = []
        for second in range(int(self.CAL_END_S)):
            block = [r for r in clean if int(r[0]) == second]
            if len(block) < 5:
                continue
            train = [r for r in clean if int(r[0]) != second]
            errors.append(tuple(abs(median(r[i] for r in block) -
                                    sum(r[i] for r in train) / len(train)) for i in (1, 2)))
        self.quality["validation_blocks"] = len(errors)
        if len(errors) < 5:
            return reject("insufficient_stable_blocks")
        worst_k, worst_e = map(max, zip(*errors))
        self.quality.update(block_fuel_error=worst_k, block_egt_error=worst_e)
        if worst_k > 36 or worst_e > 4:
            return reject("inconsistent_blocks")
        # A sustained onset near cutoff can be completely removed by MAD.
        # Evaluate the last half-second before trimming, even during acceleration.
        tail = [r for r in self.cal if r[0] >= self.CAL_END_S - .5]
        self.quality["tail_count"] = len(tail)
        if len(tail) < 6:
            return reject("missing_tail")
        tail_k = median(r[1] for r in tail) - k
        tail_e = median(r[2] for r in tail) - e
        self.quality.update(tail_fuel_shift=tail_k, tail_egt_shift=tail_e)
        if abs(tail_k) > 36 or abs(tail_e) > 4:
            return reject("terminal_drift")
        # Compare to an anchor that is independent of this calibration.
        fk = k / self.reference.fuel_k - 1
        te = (e - self.reference.egt_offset) / 300
        self.quality.update(reference=asdict(self.reference), fuel_excess=fk,
                            thermal_excess=te, reference_checks=len(self.cal_speed_checks))
        if self.cal_speed_checks and (len(self.cal_speed_checks) < 60 or
                                      abs(median(self.cal_speed_checks)) > .35):
            return reject("speed_reference_conflict")
        if (abs(k - 2400) > 24 or abs(e) > 3 or abs(fk) > .010 or abs(te) > .010
                or (min(fk, te) > .006 and abs(fk - te) <= .006)):
            return reject("reference_conflict")
        self.k, self.egt_off = k, e
        self.quality["state"] = "validated"

    def observe(self, ts, n1, ff, egt, usable, *, n1_check=None):
        self.last_reason = None
        if not finite(ts) or ts < 0 or (self.last_time is not None and ts <= self.last_time):
            return self.skip("invalid_time")
        self.advance_time(ts)
        if usable is not True:
            return self.skip("timing")
        if n1_check is not None and (not finite(n1_check) or not 20 <= n1_check <= 110):
            return self.skip("invalid_speed_check")
        if not all(finite(v) for v in (n1, ff, egt)):
            return self.skip("invalid_input")
        if not (20 <= n1 <= 110 and 0 <= ff <= 10000 and 0 <= egt <= 1800):
            return self.skip("outside_model")
        if self.quality["state"] == "rejected":
            return self.skip("uncalibrated")
        base = (n1 / 100.0) ** 3
        dt = ts - self.last_valid if self.last_valid is not None else None
        if dt is not None and dt < .8 * self.PERIOD - 1e-9:
            return self.skip("oversampled")
        self.gap_open = False
        self.used += 1
        if ts < self.CAL_END_S:
            stable = dt is not None and dt <= .1 + 1e-9 and abs(n1 - self.prev) <= 7 * dt
            if n1_check is not None:
                self.cal_speed_checks.append(n1_check - n1)
            self.cal.append((ts, ff / base, egt - (400 + 5.5 * n1), stable))
        self.last_valid, self.prev = ts, n1
        ratio = ff / (self.k * base)
        res = egt - (400.0 + 5.5 * n1 + self.egt_off)
        if ts < self.CAL_END_S:
            return {"ratio": ratio, "egt_res": res, "cusum_ff": 0.0, "cusum_egt": 0.0, "phase": "calibration"}
        # Limit the influence of a single spike. No integration across unobserved time.
        weight = min(1.0, dt / self.PERIOD) if dt else 1.0
        self.cus_ff = max(0.0, self.cus_ff + weight * (max(-.10, min(.10, ratio - 1)) - self.FF_DRIFT))
        self.cus_egt = max(0.0, self.cus_egt + weight * (max(-25, min(25, res)) - self.EGT_DRIFT))
        # Bound recovery time after prolonged excursions. At exact baseline
        # the integrators clear their thresholds in at most 16 full periods.
        self.cus_ff = min(self.cus_ff, 2 * self.FF_H)
        self.cus_egt = min(self.cus_egt, 2 * self.EGT_H)
        above = self.cus_ff > self.FF_H or self.cus_egt > self.EGT_H
        if above and self.alarm_at is None:
            self.alarm_at = ts
        if above and (not self.alarms or self.alarms[-1][1] is not None):
            if self.alarm_limit is not None and len(self.alarms) >= self.alarm_limit:
                self.alarms.pop(0)
                self.alarms_evicted += 1
            self.alarms.append([ts, None])
        elif not above and self.alarms and self.alarms[-1][1] is None:
            self.alarms[-1][1] = ts
        self.residuals.append(Residual(ts, ratio - 1, res / 300,
                                       100 * (ff / self.k) ** (1/3) - n1,
                                       res / 5.5, None if n1_check is None else n1_check - n1))
        self.residuals = self.residuals[-20:]
        outcome = classify(self.residuals, above,
                           self.cus_ff > self.FF_H and self.cus_egt > self.EGT_H)
        if outcome["diagnosis"] == "consistent_with_degradation":
            # Six consecutive supporting windows, at least a quarter second.
            if self.candidate_last is None or ts - self.candidate_last > .075:
                self.candidate_start = ts
                self.candidate_count = 0
            self.candidate_last = ts
            self.candidate_count += 1
            if self.candidate_count < 6 or ts - self.candidate_start < .25 - 1e-9:
                outcome.update(diagnosis="warning", evidence="awaiting_persistence",
                               estimated_loss_pct=None, loss_band_pct=None)
            elif self.confirmed_at is None:
                self.confirmed_at = ts
        else:
            self.candidate_start = self.candidate_last = None
            self.candidate_count = 0
        outcome["support_streak"] = self.candidate_count
        return {"ratio": ratio, "egt_res": res, "cusum_ff": self.cus_ff, "cusum_egt": self.cus_egt,
                "phase": "watch", "warning_active": above, **outcome}

    def finish(self):
        """Close an offline analysis. Never extrapolate across missing evidence."""
        if self.quality["state"] == "collecting":
            self.quality.update(state="rejected", reason="incomplete_calibration",
                                observations=len(self.cal))
        return dict(calibration=self.quality, used=self.used, skipped=self.skipped,
                    reasons=self.reasons, resets=self.resets, first_warning_s=self.alarm_at,
                    first_paired_s=self.confirmed_at, alarms=self.alarms)

