"""Optional offline model comparison. Only consumes accepted observations.
No truth labels, injection times, generator parameters or controller access.
"""
import numpy as np

# Columns: t, N1, relative fuel excess, scaled EGT excess, nominal kg/h,
# independent speed minus N1, independent cumulative consumption (kg).
SCALES = np.array([.006, .006, .12, .007])
MODELS = ("nominal", "n1_bias", "fuel_bias", "egt_bias", "loss",
          "paired_bias", "loss_and_n1")


def sample(t, n, row, nominal, check=None, mass=None):
    if not row or row.get("phase") != "watch":
        return None
    return [t, n, row["ratio"] - 1, row["egt_res"] / 300, nominal,
            None if check is None else check - n, mass]


def relative_mass(block):
    """Independent total consumption relative to trapezoidal nominal integral."""
    t, q, m = block[:, 0], block[:, 4], block[:, 6]
    nominal = np.dot(np.diff(t), q[:-1] + q[1:]) / 7200
    return (m[-1] - m[0]) / nominal - 1


def infer(blocks, with_meter, with_speed):
    # Eight consecutive half-second blocks. Adjacent blocks share one endpoint
    # for integration. Level statistics use disjoint, right-closed samples.
    obs = np.array([[np.median(b[1:, 2]), np.median(b[1:, 3]),
                     np.median(b[1:, 5]) if with_speed else 0.,
                     relative_mass(b) if with_meter else 0.] for b in blocks])
    centers = np.array([np.median(b[1:, 1]) for b in blocks])
    nominal = np.array([b[:, 4] for b in blocks])
    rpm = np.array([b[:, 1] for b in blocks])
    dt = np.array([np.diff(b[:, 0]) for b in blocks])
    weights = np.zeros_like(nominal)
    weights[:, :-1] += dt
    weights[:, 1:] += dt
    weights *= nominal
    weights /= weights.sum(axis=1, keepdims=True)
    use = np.array([True, True, with_speed, with_meter])
    train = obs[:4]
    # Estimate free parameters only on the first two seconds. The next two
    # seconds score each fixed prediction. Absolute loss reduces spike leverage.
    corrections = np.linspace(-2., 2., 161)
    ratio = (1 + corrections[:, None] / centers) ** 3
    mass_ratio = np.sum(weights * (1 + corrections[:, None, None] / rpm) ** 3, axis=2)
    thermal = corrections[:, None] * (5.5 / 300)
    ff, heat = np.median(train[:, :2], axis=0)
    losses = np.median(np.concatenate(((1 + train[:, 0]) / ratio[:, :4] - 1,
                                        train[:, 1] - thermal), axis=1), axis=1)
    fits = []
    for model in MODELS:
        physical = model in ("loss", "loss_and_n1")
        speed = model in ("n1_bias", "loss_and_n1")
        x = np.clip(losses, .012, .12) if physical else np.zeros(len(corrections))
        gain = float(np.clip(ff, -.15, .15)) if model in ("fuel_bias", "paired_bias") else 0.
        offset = float(np.clip(heat, -.15, .15)) if model in ("egt_bias", "paired_bias") else 0.
        pred = np.zeros((len(corrections), 8, 4))
        pred[:, :, 0] = ratio * (1 + x[:, None]) * (1 + gain) - 1
        pred[:, :, 1] = thermal + x[:, None] + offset
        pred[:, :, 2] = corrections[:, None]
        pred[:, :, 3] = mass_ratio * (1 + x[:, None]) - 1
        residual = np.abs(pred - obs) / SCALES
        cost = np.mean(np.minimum(residual[:, :, use], 6), axis=2)
        allowed = np.abs(corrections) >= .30 - 1e-10 if speed else corrections == 0
        train_cost = cost[:, :4].mean(axis=1)
        j = int(np.argmin(np.where(allowed, train_cost, np.inf)))
        # Require meaningful sensor offsets, avoiding nested near-zero fits.
        if (model in ("fuel_bias", "paired_bias") and abs(gain) < .009
                or model in ("egt_bias", "paired_bias") and abs(offset) < .009):
            continue
        score = float(cost[j, 4:].mean())
        worst = float(np.max(np.median(residual[j, 4:, use], axis=1)))
        fits.append(dict(model=model, score=score, train=float(train_cost[j]),
                         worst=worst, correction_pct=float(corrections[j]),
                         loss_pct=float(100 * x[j] / (1 + x[j])),
                         gain_pct=100 * gain, egt_offset_c=300 * offset,
                         check_blocks=cost[j, 4:].tolist()))
    fits.sort(key=lambda r: r["score"])
    first = fits[0]
    margin = fits[1]["score"] - first["score"]
    status = first["model"]
    if (first["worst"] > 1.75 or first["score"] > 1.1 or first["train"] > 1.1
            or max(first["check_blocks"]) > 2.0 or abs(first["correction_pct"]) >= 2):
        status = "outside_model"
    elif not with_meter and status in ("loss", "loss_and_n1"):
        # Coordinated fuel/EGT drift can reproduce the same response exactly.
        status = "ambiguous"
    elif not with_meter and status == "paired_bias" and abs(ff - heat) < .012 and min(ff, heat) > .009:
        status = "ambiguous"
    elif margin < .32:
        status = "ambiguous"
    return dict(status=status, margin=margin, fits=fits,
                loss_pct=first["loss_pct"] if status in ("loss", "loss_and_n1") else None,
                actual_blocks=[[float(v) if use[i] else None for i, v in enumerate(row)] for row in obs])


def assess(rows, ablate=False):
    """A single decision at the end of an uninterrupted 4 s lookback."""
    if len(rows) != 81 or any(r is None for r in rows):
        return {"status": "insufficient_evidence", "reason": "coverage"}
    a = np.asarray(rows, dtype=float)
    if a.shape != (81, 7) or not np.isfinite(a[:, :5]).all() or (a[:, [1, 4]] <= 0).any():
        return {"status": "insufficient_evidence", "reason": "input"}
    if (np.abs(np.diff(a[:, 0]) - .05) > .005).any() or abs(a[-1, 0] - a[0, 0] - 4) > .05:
        return {"status": "insufficient_evidence", "reason": "cadence"}
    speed, meter = [bool(np.isfinite(a[:, i]).all()) for i in (5, 6)]
    if any(not np.isnan(a[:, i]).all() and not np.isfinite(a[:, i]).all() for i in (5, 6)):
        return {"status": "insufficient_evidence", "reason": "partial_reference"}
    if meter and (np.any(np.diff(a[:, 6]) < 0) or np.any(a[:, 6] < 0)):
        return {"status": "insufficient_evidence", "reason": "counter_reset"}
    if meter:
        expected = np.diff(a[:, 0]) * (a[1:, 4] + a[:-1, 4]) / 7200
        if np.any(np.diff(a[:, 6]) > 2 * expected) or np.any(np.diff(a[:, 6]) < .4 * expected):
            return {"status": "insufficient_evidence", "reason": "counter_resolution_or_jump"}
    blocks = [a[i:i+11] for i in range(0, 80, 10)]
    result = infer(blocks, meter, speed)
    result.update(start_s=float(a[0, 0]), end_s=float(a[-1, 0]), speed_check=speed, meter=meter)
    if meter:
        result["consumed_kg"] = float(a[-1, 6] - a[0, 6])
        # Refit after perturbing only the incremental counter gain. The
        # tolerance is a sensitivity experiment, not an instrument spec.
        tests = []
        for factor in (.995, 1.005):
            shifted = a.copy()
            shifted[:, 6] = (a[:, 6] - a[0, 6]) * factor
            alt = infer([shifted[i:i+11] for i in range(0, 80, 10)], True, speed)
            tests.append(alt["status"])
        result["meter_sensitivity"] = tests
        if result["status"] not in ("outside_model", "ambiguous") and any(
                x != result["status"] for x in tests):
            result.update(status="ambiguous", reason="meter_sensitive", loss_pct=None)
    if ablate:
        result["without_meter"] = infer(blocks, False, speed)["status"] if meter else None
        if speed:
            # Remove the column entirely, as if no witness was supplied.
            reduced = [list(r[:5]) + [None, r[6]] for r in a]
            result["without_speed_check"] = assess(reduced)["status"]
        else:
            result["without_speed_check"] = None
    return result


def validate_meter(cal):
    """Compare 1 s mass increments with primary flow before health monitoring."""
    # Test the sequence before partitioning; a reset exactly at an integer
    # second is otherwise hidden in a boundary between two accepted blocks.
    if cal:
        a = np.asarray(cal, dtype=float)
        if (not np.isfinite(a).all() or (a[:, 2] < 0).any() or
                (np.diff(a[:, 0]) <= 0).any() or (np.diff(a[:, 2]) < 0).any()):
            return dict(state="rejected", reason="invalid_calibration_meter")
        expected = np.diff(a[:, 0]) * (a[1:, 1]+a[:-1, 1])/7200
        close = np.diff(a[:, 0]) <= .055
        step = np.diff(a[:, 2])
        if np.any(close & ((step < .4 * expected) | (step > 2 * expected))):
            return dict(state="rejected", reason="counter_resolution_or_jump")
    increments = []
    for sec in range(10):
        block = [r for r in cal if sec <= r[0] < sec+1]
        if len(block) < 16:
            continue
        t, q, m = np.array(block, dtype=float).T
        if (not np.isfinite(m).all() or (np.diff(m) < 0).any() or m[0] < 0):
            return dict(state="rejected", reason="invalid_calibration_meter")
        if (np.abs(np.diff(t)-.05) > .005).any():
            continue
        expected = np.dot(np.diff(t), q[:-1]+q[1:])/7200
        if expected > 0:
            increments.append((m[-1]-m[0])/expected - 1)
    if len(increments) < 5:
        return dict(state="rejected", reason="meter_coverage")
    offset = float(np.median(increments))
    worst = max(abs(v) for v in increments)
    valid = abs(offset) <= .01 and worst < .025
    return dict(state="accepted" if valid else "rejected", blocks=len(increments),
                relative_error=offset, worst=float(worst))


def audit(series, raw, calibration=None):
    """Recompute each second. Never bridge a skipped window or reuse a stale result."""
    if len(raw) != len(series):
        raise ValueError("inconsistent observations")
    meter_check = validate_meter(calibration) if calibration is not None else {"state": "absent"}
    stops = list(range(80, len(raw), 20))
    if raw and (not stops or stops[-1] != len(raw) - 1):
        stops.append(len(raw) - 1)
    windows = []
    for j in stops:
        if meter_check["state"] == "rejected":
            result = {"status": "insufficient_evidence", "reason": "meter_calibration"}
        else:
            result = assess(raw[max(0, j-80):j+1], ablate=True)
        result["index"] = j
        result["time_s"] = series[j]["t"]
        windows.append(result)
    return dict(schema="chronogate.evidence/1", windows=windows, meter_check=meter_check)

