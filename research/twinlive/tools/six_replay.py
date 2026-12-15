"""Join simulated values by exact sample identity with a verified QNX schedule.
This fixture uses 6 sources at the same phase. No nearest-neighbour substitution.
"""
import csv
import hashlib
import json
from collections import Counter
from pathlib import Path

from avionics_sim import Run
from live import Live

ROOT = Path(__file__).resolve().parents[1]
COLUMNS = {"ECU": "n1_pct", "FUEL_FLOW": "fuel_kg_h", "EGT": "egt_c",
           "N1_CHECK": "n1_check_pct", "TANK_USED": "tank_used_kg", "INVENTORY_USED": "inventory_used_kg"}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def join(schedule, path):
    if schedule.data["receipt"]["terminal_status"] != "COMPLETE":
        raise ValueError("not a complete supervised run")
    if set(schedule.by_name) != set(COLUMNS) or set(schedule.windows) != {1}:
        raise ValueError("wrong source layout")
    windows = sorted(schedule.windows[1], key=lambda w: w["ref_sequence"])
    with path.open(newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows or len(windows) != len(rows) or len(rows) != 401:
        raise ValueError("sample count")
    for i, (w, r) in enumerate(zip(windows, rows)):
        if (w["ref_sequence"] != i or w["ref_boot_id"] != 1 or
                w["ref"] != i * 50000000 or float(r["time_s"]) != i/20):
            raise ValueError("reference sequence or timestamp mismatch")
        if r["verdict"] != "PASS":
            raise ValueError("use a complete synthetic value fixture")
        if w["verdict"] == "PASS":
            for source in COLUMNS:
                member = w["selected"].get(schedule.by_name[source])
                if not member or (member["boot_id"], member["sequence"],
                                  schedule.true_time(member)) != (1, i, w["ref"]):
                    raise ValueError("wrong window member")
        else:
            for field in COLUMNS.values():
                r[field] = ""
        r["verdict"] = w["verdict"]
        yield r


def main():
    directory = ROOT / "example/six"
    run = Run(str(directory), "qnx")
    if digest(directory / "config.conf") != digest(ROOT / "native/six.conf"):
        raise ValueError("unexpected schedule configuration")
    output = ROOT / "results"
    report = dict(source="separate synthetic values joined to verified timing",
                  timing_receipt=run.data["receipt"]["sha256"], cases={})
    for case in ("coordinated", "loss", "nominal"):
        path = ROOT / "example/qnx_live" / (case + ".csv")
        rows = list(join(run, path))
        monitor = Live(rows[0].keys(), independent=True)
        dest = output / ("six_" + case + ".csv")
        with dest.open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)
        events = [monitor.push(r) for r in rows]
        evaluated = [r for r in events if "end_s" in r]
        report["cases"][case] = dict(source_hash=digest(path), joined_hash=digest(dest),
            by_verdict=Counter(r["verdict"] for r in rows),
            withheld=[i for i, r in enumerate(rows) if r["verdict"] != "PASS"],
            summary=monitor.finish(), evaluated=evaluated)
        print(case, report["cases"][case]["by_verdict"], evaluated[-1]["status"])
    (output / "six.json").write_text(json.dumps(report, indent=2, allow_nan=False), encoding="utf-8")


if __name__ == "__main__":
    main()

