"""Longer, chronologically separated holdout with no fit on the second interval."""
import argparse
import csv
import hashlib
import io
import json
from pathlib import Path
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from validate_fdr import HEADER, INVALID, LB_KG, STOP, Reference, ingest, metrics

START_NEW, STOP_NEW = 288541, 288861
DIGEST = {
    1: "a89f7b02564468e42e40a6da248177da4149da491965437b56980ee8b7cf41d4",
    2: "7c946d959ef3ac173162a0d858fe692fc277399149b105f375592977b88e0ee4",
}


def check(e, raw):
    if hashlib.sha256(raw).hexdigest() != DIGEST[e]:
        raise ValueError("unexpected input hash")


def extract(path):
    rows = {e: {i: [""]*8 for i in range(START_NEW, STOP_NEW)} for e in DIGEST}
    with path.open(encoding="utf-8-sig", errors="replace", newline="") as f:
        stream = csv.reader(f)
        names = next(r for r in stream if r and r[0] == "Time")
        units = next(stream)
        next(stream)
        columns = {}
        for e in DIGEST:
            columns[e] = [names.index(f"Eng{e} {key}") for key in
                          ("N1", "N2 Actual", "Fuel Flow", "EGT")]
            if [units[i] for i in columns[e]] != ["(%RPM)", "(%RPM)", "(pph)", "(degC)"]:
                raise ValueError("wrong units")
        for row in stream:
            second = int(float(row[0]))
            if second < START_NEW:
                continue
            if second >= STOP_NEW:
                break
            for e in DIGEST:
                for j, c in enumerate(columns[e]):
                    if row[c]:
                        if rows[e][second][2*j]:
                            raise ValueError("multiple samples, expected native-rate CSV")
                        rows[e][second][2*j:2*j+2] = [row[0], row[c]]
    for e in DIGEST:
        buf = io.StringIO(newline="")
        writer = csv.writer(buf, lineterminator="\n")
        writer.writerow(HEADER)
        for t, vals in rows[e].items():
            writer.writerow([t, *vals])
        raw = buf.getvalue().encode()
        check(e, raw)
        (HERE / f"late{e}.csv").write_bytes(raw)


def read_test(e):
    path = HERE / f"late{e}.csv"
    if not path.exists():
        raise SystemExit(f"{path.name} is not distributed with the repository. Download the ExactSample CSV "
                         "named in field/README_RU.md and run: python field/additional/holdout.py --extract FILE "
                         "(the extract is checked against its SHA-256 before it is written)")
    raw = path.read_bytes()
    check(e, raw)
    stream = csv.reader(io.StringIO(raw.decode()))
    if next(stream) != HEADER:
        raise ValueError("wrong header")
    a = []
    counts = dict(missing=0, invalid=0, complete=0)
    for i, row in enumerate(stream, START_NEW):
        if len(row) != 9 or int(row[0]) != i:
            raise ValueError("unexpected row")
        if not all(row):
            counts["missing"] += 1
            continue
        t = list(map(float, row[1::2]))
        y = list(map(float, row[2::2]))
        if not (all(i <= s < i+1 for s in t) and all(0 < v < m for v, m in zip(y, INVALID))):
            counts["invalid"] += 1
            continue
        a.append([i, t[0], y[0], y[1], y[2]*LB_KG, y[3], max(t)-min(t)])
        counts["complete"] += 1
    if sum(counts.values()) != STOP_NEW - START_NEW:
        raise ValueError("wrong number of rows")
    return np.asarray(a), counts


def evaluate(e):
    train, train_counts = ingest(e)
    x, y = train[:, 2:4], train[:, 4:6]
    mu, sd = x.mean(axis=0), x.std(axis=0)
    z = (x - mu) / sd
    center = y.mean(axis=0)
    median = np.median(y, axis=0)
    coef = np.linalg.solve(z.T @ z + np.eye(2), z.T @ (y - center))
    # Model is fixed before the holdout is read.
    test, counts = read_test(e)
    t, target = test[:, 2:4], test[:, 4:6]
    estimate = center + ((t - mu)/sd) @ coef
    ref = Reference()
    simulated = np.column_stack((ref.fuel_k*(t[:, 0]/100)**3,
                                 400 + 5.5*t[:, 0] + ref.egt_offset))
    prev = np.vstack([y[-1:], target[:-1]])
    return dict(engine=e, training=train_counts, holdout=counts,
                n1_range=[float(t[:, 0].min()), float(t[:, 0].max())],
                max_skew_ms=round(float(test[:, 6].max()*1000), 2),
                frozen_local_ridge=metrics(target, estimate),
                frozen_median=metrics(target, median),
                previous_available=metrics(target, prev),
                synthetic_reference=metrics(target, simulated),
                model=dict(mean_n=x.mean(axis=0).tolist(), std_n=sd.tolist(),
                           mean_targets=center.tolist(), coefficients=coef.tolist()))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--extract", type=Path)
    args = cli.parse_args()
    if args.extract:
        extract(args.extract)
    results = dict(training_end_exclusive=STOP, holdout_start=START_NEW,
                   holdout_end_exclusive=STOP_NEW, gap_s=START_NEW - STOP,
                   separate_flight=False, diagnostic_validation=False,
                   engines=[evaluate(e) for e in DIGEST])
    text = json.dumps(results, indent=2, allow_nan=False)
    (HERE / "results.json").write_bytes((text + "\n").encode())
    print(text)


if __name__ == "__main__":
    main()
