"""Native 1 Hz companion. Predict an observed channel vector one second ahead.
No interpolated frames, no 20 Hz thresholds, no physical fault classification.
"""
import json
from pathlib import Path

import numpy as np
from validate_fdr import ingest, metrics
from additional.holdout import read_test

HERE = Path(__file__).resolve().parent


def pairs(a):
    # Adjacent complete bins only, never carry an observation over a missing bin.
    eligible = np.diff(a[:, 0]) == 1
    return a[:-1][eligible, 2:6], a[1:][eligible, 4:6]


def fit(a):
    x, y = pairs(a)
    if len(x) < 30:
        raise ValueError("insufficient adjacent data")
    center = x.mean(axis=0)
    scale = x.std(axis=0)
    z = (x - center) / np.maximum(scale, 1e-6)
    coef = np.linalg.solve(z.T @ z + 10*np.eye(4), z.T @ (y - x[:, 2:]))
    return center, scale, coef


def candidate(x, weights):
    center, scale, coef = weights
    return x[:, 2:] + ((x - center) / np.maximum(scale, 1e-6)) @ coef


class Recorder:
    """Choose whether to use each delta estimate on a chronological validation split."""
    def __init__(self, train):
        split = train[0, 0] + 180
        earlier = train[train[:, 0] < split]
        later = train[train[:, 0] >= split]
        x, y = pairs(later)
        if len(x) < 25:
            raise ValueError("insufficient validation transitions")
        errors = np.abs(candidate(x, fit(earlier)) - y)
        control = np.abs(x[:, 2:] - y)
        self.enable = errors.mean(axis=0) < .95 * control.mean(axis=0)
        self.weights = fit(train)
        self.lo, self.hi = train[:, 2:4].min(axis=0), train[:, 2:4].max(axis=0)
        self.last = None

    def push(self, t, values):
        if self.last is not None and t <= self.last:
            raise ValueError("time must increase")
        self.last = t
        x = np.asarray(values, dtype=float)
        if x.shape != (4,) or not np.isfinite(x).all():
            return None
        if np.any(x[:2] < self.lo) or np.any(x[:2] > self.hi):
            return None
        return np.where(self.enable, candidate(x[None, :], self.weights)[0], x[2:])


def evaluate(engine):
    train, _ = ingest(engine)
    model = Recorder(train)
    holdout, _ = read_test(engine)
    preds, targets, previous = [], [], []
    next_prediction = None
    for r in holdout:
        if next_prediction is not None and r[0] == next_prediction[0]:
            preds.append(next_prediction[1])
            targets.append(r[4:6])
            previous.append(next_prediction[2])
        pred = model.push(r[0], r[2:6])
        next_prediction = (r[0]+1, pred, r[4:6]) if pred is not None else None
    if not preds:
        raise ValueError("no comparable pairs")
    return dict(engine=engine, learned_delta_enabled=model.enable.tolist(),
                order=["flow_kg_h", "egt_c"], evaluated=len(preds),
                eligible_adjacent=len(pairs(holdout)[0]), model=metrics(np.array(targets), np.array(preds)),
                persistence=metrics(np.array(targets), np.array(previous)))


if __name__ == "__main__":
    result = dict(task="native one-second prediction only", fault_labels=False,
                  engines=[evaluate(i) for i in (1, 2)])
    data = json.dumps(result, indent=2, allow_nan=False)
    print(data)
    (HERE / "causal.json").write_text(data, encoding="utf-8")

