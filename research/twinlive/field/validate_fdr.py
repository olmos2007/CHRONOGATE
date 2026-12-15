"""Offline empirical transfer check on native-rate flight recorder data."""
import argparse
import csv
import hashlib
import io
import json
import math
from pathlib import Path
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))
from engine_health import Reference
from evidence import assess

START, SPLIT, STOP = 288201, 288381, 288501
HASHES = {
    1: "d609d009d50554de1c578626cbed181d7205b315cc81f071f2b4c33a28497c9d",
    2: "04664bfc36747906ef80e02e1cc091ee5317b94595e744be67b12f686c65836e",
}
HEADER = "recorder_second,n1_s,n1_pct,n2_s,n2_pct,flow_s,flow_lb_h,egt_s,egt_c".split(",")
INVALID = (127.88, 127.875, 16368., 1023.)
LB_KG = .45359237


def extract(original):
    """Reconstruct bundled numeric subsets from the archived ExactSample table."""
    values = {e: {t: [""] * 8 for t in range(START, STOP)} for e in HASHES}
    with original.open(encoding="utf-8-sig", errors="replace", newline="") as f:
        reader = csv.reader(f)
        names = next(r for r in reader if r and r[0] == "Time")
        units = next(reader)
        next(reader)  # CSV conversion metadata
        selected = {}
        for e in HASHES:
            fields = ["N1", "N2 Actual", "Fuel Flow", "EGT"]
            selected[e] = [names.index(f"Eng{e} {k}") for k in fields]
            if [units[i] for i in selected[e]] != ["(%RPM)", "(%RPM)", "(pph)", "(degC)"]:
                raise ValueError("wrong measurement units")
        for row in reader:
            t = math.floor(float(row[0]))
            if t >= STOP:
                break
            if t < START:
                continue
            for e in HASHES:
                for j, col in enumerate(selected[e]):
                    if row[col]:
                        if values[e][t][2*j]:
                            raise ValueError("not the sparse native-rate export")
                        values[e][t][2*j:2*j+2] = [row[0], row[col]]
    for e in HASHES:
        buf = io.StringIO(newline="")
        writer = csv.writer(buf, lineterminator="\n")
        writer.writerow(HEADER)
        for t, vals in values[e].items():
            writer.writerow([t, *vals])
        content = buf.getvalue().encode()
        verify(e, content)
        (HERE / f"engine{e}.csv").write_bytes(content)


def verify(engine, content):
    if hashlib.sha256(content).hexdigest() != HASHES[engine]:
        raise ValueError(f"engine {engine}: changed measurement subset")


def ingest(engine):
    path = HERE / f"engine{engine}.csv"
    if not path.exists():
        raise SystemExit(f"{path.name} is not distributed with the repository. Download the ExactSample CSV "
                         "named in field/README_RU.md and run: python field/validate_fdr.py --extract FILE "
                         "(the extract is checked against its SHA-256 before it is written)")
    raw = path.read_bytes()
    verify(engine, raw)
    reader = csv.reader(io.StringIO(raw.decode()))
    if next(reader) != HEADER:
        raise ValueError("wrong header")
    counts = dict(complete=0, missing=0, invalid=0)
    rows = []
    for i, row in enumerate(reader, START):
        if len(row) != len(HEADER) or int(row[0]) != i:
            raise ValueError("unexpected shape or timestamp")
        if any(not cell for cell in row):
            counts["missing"] += 1
            continue
        stamps = list(map(float, row[1::2]))
        readings = list(map(float, row[2::2]))
        if (not all(i <= t < i+1 for t in stamps)
                or not all(math.isfinite(v) and 0 < v < sentinel
                           for v, sentinel in zip(readings, INVALID))):
            counts["invalid"] += 1
            continue
        n1, n2, flow, temp = readings
        rows.append([i, stamps[0], n1, n2, flow * LB_KG, temp, max(stamps)-min(stamps)])
        counts["complete"] += 1
    if sum(counts.values()) != STOP - START:
        raise ValueError("incomplete extract")
    return np.array(rows), counts


def metrics(actual, predicted):
    mae = np.mean(np.abs(actual - predicted), axis=0)
    return dict(flow_mae_kg_h=round(float(mae[0]), 3), egt_mae_c=round(float(mae[1]), 3))


def evaluate(engine):
    a, counts = ingest(engine)
    fit = a[:, 0] < SPLIT
    test = ~fit
    if min(fit.sum(), test.sum()) < 30:
        raise ValueError("insufficient observations")
    ref = Reference()
    expected = np.column_stack((ref.fuel_k * (a[:, 2] / 100)**3,
                                400. + 5.5 * a[:, 2] + ref.egt_offset))
    # Explicit cadence test on the real N1 clock. No upsampling, no fabricated
    # timing verdicts, no synthesized independent sensors or diagnosis.
    records = [[float(x[1]), float(x[2]), float(x[4]/q - 1), float((x[5]-e)/300),
                float(q), None, None] for x, (q, e) in zip(a, expected)]
    gate = assess(records[:81])
    if gate.get("status") != "insufficient_evidence" or gate.get("reason") != "cadence":
        raise RuntimeError("wrong-rate archive was not rejected")
    # Estimate simultaneous FF/EGT at the end of each bin. This is a
    # reconstruction experiment; it does not forecast the next second.
    x, y = a[:, 2:4], a[:, 4:6]
    center = x[fit].mean(axis=0)
    scale = x[fit].std(axis=0)
    if np.any(scale <= 0):
        raise ValueError("no training variation")
    z = (x - center) / scale
    target_mean = y[fit].mean(axis=0)
    coeff = np.linalg.solve(z[fit].T @ z[fit] + np.eye(2),
                            z[fit].T @ (y[fit] - target_mean))
    estimate = target_mean + z[test] @ coeff
    baseline = np.median(y[fit], axis=0)
    # Hold the last available observation across gaps only as a comparator.
    previous = y[np.flatnonzero(test) - 1]
    return dict(engine=engine, seconds=counts, training=int(fit.sum()), held_out=int(test.sum()),
                n1_pct_range=[float(x[:, 0].min()), float(x[:, 0].max())],
                max_skew_ms=round(float(a[:, 6].max() * 1000), 2),
                cadence_guard=gate, diagnostic_validation=False,
                synthetic_reference=metrics(y[test], expected[test]),
                training_median=metrics(y[test], baseline),
                previous_available=metrics(y[test], previous),
                local_ridge_n1_n2=metrics(y[test], estimate))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--extract", type=Path, help="optional archived ExactSample CSV")
    args = parser.parse_args()
    if args.extract:
        extract(args.extract)
    result = dict(dataset="NTSB DCA22WA102 ExactSample", start_s=START, split_s=SPLIT,
                  stop_exclusive_s=STOP, native_hz=1, engines=[evaluate(e) for e in HASHES])
    s = json.dumps(result, indent=2, allow_nan=False)
    print(s)
    (HERE / "results.json").write_bytes((s + "\n").encode())


if __name__ == "__main__":
    main()
