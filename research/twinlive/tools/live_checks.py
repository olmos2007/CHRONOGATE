"""Replay stored measurements. Include both healthy and corrupted witnesses."""
from pathlib import Path
import csv
from collections import Counter
import json
import tempfile
import random
from statistics import median
from math import ceil
from lab_cases import fixture
from live import Live

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "results"


def read(path):
    with path.open() as f:
        return list(csv.DictReader(f))


def evaluate(rows, trust=False):
    obj = Live(rows[0], independent=trust)
    arr = [obj.push(r) for r in rows]
    summary = obj.finish()
    supported = [r["time_s"] for r in arr if r["loss_pct"] is not None]
    return dict(final=arr[-1]["status"], first_supported=supported[0] if supported else None,
                summary=summary, evaluations=[r for r in arr if "end_s" in r])


def measured(case):
    path = OUT / ("verified_" + case)
    raw = read(path / "input.csv")
    recorded = [json.loads(s) for s in (path / "events.jsonl").read_text().splitlines()]
    if raw != read(ROOT / "example/qnx_live" / (case+".csv")):
        raise ValueError("live and fixture CSV differ")
    m = Live(raw[0], independent=True)
    if len(raw) != len(recorded) or len(raw) != 401:
        raise ValueError("wrong capture length")
    for row, prior in zip(raw, recorded):
        decision = m.push(row)
        if any(prior[k] != v for k, v in decision.items() if k != "compute_us"):
            raise ValueError("live and replay decision differ")
    times = sorted(r["compute_us"]/1000 for r in recorded)
    trials = [r for r in recorded if "end_s" in r]
    if trials[0]["emitted_ms"] >= recorded[-1]["received_ms"]:
        raise ValueError("not demonstrated before EOF")
    return dict(rows=len(raw), duration_ms=recorded[-1]["received_ms"],
                p99_compute_ms=times[ceil(.99*len(times))-1], max_compute_ms=max(times),
                median_compute_ms=median(times), host_compute_over_50ms=sum(t >= 50 for t in times),
                evaluated=trials)


def stress():
    """Repeat TwinLab's same seeds and primary channels. Generate the
    additional instrument directly from simulated physical state."""
    from math import sin
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "fixture.csv"
        runs = []
        for seed in range(600,610):
            fixture(path, "paired_bias", seed, 75)
            rows = read(path)
            rng = random.Random(32000+seed)
            previous = total = 0.
            for i, r in enumerate(rows):
                t = i/20
                # Same physical state as lab_cases, no reading from fuel or tank.
                n = 75 + 6 * sin(max(t-10, 0) * 1.7)
                q = 2400*(n/100)**3
                if i:
                    total += (q+previous)*.025/3600*(1+rng.gauss(0,.003))
                previous = q
                r["inventory_used_kg"] = str(total)
            for case in ("no_inventory", "separate", "shared_default", "shared_trusted"):
                tested = [r.copy() for r in rows]
                for k in ("tank_used_kg", "inventory_used_kg"):
                    if k == "inventory_used_kg" and not case.startswith("shared"):
                        continue
                    base = float(tested[240][k])
                    for r in tested[240:]:
                        r[k] = str(base + (float(r[k])-base)/.96)
                if case == "no_inventory":
                    for r in tested:
                        del r["inventory_used_kg"]
                result = evaluate(tested, case in ("separate","shared_trusted"))
                runs.append(dict(seed=seed, scenario=case, final=result["final"],
                                 first_supported=result["first_supported"]))
        return runs


def main():
    captured = {case:measured(case) for case in ("loss","coordinated")}
    trials = stress()
    cases = {}
    for path in sorted((ROOT / "example/qnx_live").glob("*.csv")):
        if path.stem == "paced":
            continue
        rows = read(path)
        cases[path.stem] = evaluate(rows, "inventory_used_kg" in rows[0] and path.stem!="all_bias")
    old = evaluate(read(ROOT/"example/archive.csv"))
    for case in ("no_inventory","separate","shared_default"):
        selected = [r for r in trials if r["scenario"] == case]
        if any(r["first_supported"] is not None for r in selected):
            raise ValueError("unsupported diagnosis: "+case)
    for k in sorted({r["scenario"] for r in trials}):
        print(k, dict(Counter(r["final"] for r in trials if r["scenario"]==k)))
    if old["first_supported"] is not None or cases["coordinated"]["first_supported"] is not None:
        raise ValueError("missing evidence incorrectly treated as loss")
    if cases["loss"]["final"]!="conditional_loss":
        raise ValueError("positive control failed")
    bundle = dict(captured=captured, stress=trials, qnx=cases, archive=old)
    (OUT/"live_summary.json").write_text(json.dumps(bundle, indent=2, allow_nan=False), encoding="utf-8")


if __name__ == "__main__":
    main()

