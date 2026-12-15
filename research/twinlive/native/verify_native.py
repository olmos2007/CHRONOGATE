"""Check the target-produced synthetic CSVs and their accounting, without NumPy."""
import argparse
import csv
import math
from pathlib import Path


FIELDS = "time_s n1_pct fuel_kg_h egt_c verdict n1_check_pct tank_used_kg inventory_used_kg".split()
CASES = "nominal loss coordinated paired_bias n1_bias dropout all_bias loss_and_n1 omit inventory_fault".split()


def require(test, detail):
    if not test:
        raise ValueError(detail)


def read(directory, name):
    path = directory / (name + ".csv")
    with path.open(encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        fields = FIELDS[:-1] if name == "no_inventory" else FIELDS
        require(reader.fieldnames == fields, f"{path} invalid header")
        values = list(reader)
    total = 21 if name == "paced" else 401
    ids = [i for i in range(total) if not (name == "omit" and 362 <= i <= 366)]
    require(len(values) == len(ids), f"{name} count")
    prior = None
    for index, row in zip(ids, values):
        require(None not in row and None not in row.values(), f"{name} {index} partial")
        require(all(math.isfinite(float(row[k])) for k in fields if k != "verdict"), f"{name} {index} numeric")
        require(float(row["time_s"]) == index / 20, f"{name} {index} time")
        status = "INDETERMINATE" if name == "dropout" and 362 <= index <= 366 else "PASS"
        require(row["verdict"] == status, f"{name} {index} verdict")
        if prior:
            for k in fields[6:]:
                require(float(row[k]) > float(prior[k]), f"{name} {index} counter {k}")
        prior = row
    log = directory / (name + ".log")
    summary = None
    if log.exists():
        summary = dict(item.split("=", 1) for item in log.read_text(encoding="utf-8-sig").split() if "=" in item)
        for key, value in dict(planned=total, written=len(ids), omitted=total - len(ids),
                               incomplete=0, error=0, synthetic=1, indeterminate=5 if name == "dropout" else 0,
                               paced=int(name == "paced"), inventory=int(name != "no_inventory")).items():
            require(int(summary[key]) == value, f"{log} {key}")
    return values, summary


def verify(directory, names, strict):
    runs = {}
    logs = 0
    for name in names:
        rows, log = read(directory, name)
        runs[name] = rows
        logs += int(log is not None)
        if strict:
            require(log is not None, f"{name} missing summary")
    pairs = 0
    for a, b, fields in [("loss", "coordinated", FIELDS[:-1]),
                         ("loss", "all_bias", FIELDS),
                         ("paired_bias", "loss", FIELDS[:6]),
                         ("nominal", "coordinated", ["inventory_used_kg"]),
                         ("nominal", "paired_bias", FIELDS[6:]),
                         ("loss", "no_inventory", FIELDS[:-1])]:
        if a in runs and b in runs:
            require(all(left[k] == right[k] for left, right in zip(runs[a], runs[b]) for k in fields),
                    f"matched fixtures differ for {a}/{b}")
            pairs += 1
    if {"coordinated", "loss"} <= runs.keys():
        k = "inventory_used_kg"
        require(float(runs["loss"][-1][k]) > float(runs["coordinated"][-1][k]), "inventory contrast missing")
    print(f"OK runs={len(runs)} rows={sum(map(len, runs.values()))} summaries={logs} matched_pairs={pairs}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--cases", nargs="+", default=CASES + ["paced", "no_inventory"])
    parser.add_argument("--strict", action="store_true", help="require the companion .log files")
    args = parser.parse_args()
    verify(args.directory, args.cases, args.strict)
