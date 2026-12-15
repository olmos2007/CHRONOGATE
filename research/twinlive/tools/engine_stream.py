"""CSV adapter and optional synthetic two-spool observer. Python 3.10+."""
import argparse
import csv
import json
import math
from collections import Counter
from pathlib import Path

from engine_health import Reference, Twin, finite

REQUIRED = {"time_s", "n1_pct", "fuel_kg_h", "egt_c", "verdict"}
DYNAMIC = {"n2_pct", "inlet_c", "inlet_kpa", "compressor_kpa"}


class Observer:
    """Simple nominal observer for the extended *simulator* fixture only.

    Use measured inlet conditions instead of inferring them from altitude.
    State is advanced only on valid samples. Missing history requires settling.
    """
    def __init__(self, reference=None, *, alarm_limit=None):
        self.twin = Twin(reference, alarm_limit=alarm_limit)
        self.time = self.n2 = self.egt = None
        self.settle_until = -1.0
        self.transients = 0

    def step(self, t, n1, fuel, egt, usable, check, n2, temp, p, p3):
        twin = self.twin
        if not finite(t) or t < 0 or (twin.last_time is not None and t <= twin.last_time):
            return twin.skip("invalid_time")
        if not usable:
            return twin.observe(t, None, None, None, False)
        readings = (n1, fuel, egt, n2, temp, p, p3)
        if (not all(finite(x) for x in readings) or not 20 <= n1 <= 110
                or not 0 <= fuel <= 10000 or not 0 <= egt <= 1800
                or not 15 <= n2 <= 115 or not -65 <= temp <= 55
                or not 15 <= p <= 110 or not p <= p3 <= 4500
                or (check is not None and (not finite(check) or not 20 <= check <= 110))):
            return self._skip(t, "invalid_extended_input")
        dt = t - self.time if self.time is not None else None
        if dt is not None and dt < .04 - 1e-9:
            return self._skip(t, "oversampled")
        theta = (temp + 273.15) / 288.15
        demand = 18 + .84 * n1 / math.sqrt(theta)
        if dt is None or dt > twin.MAX_GAP:
            self.n2 = demand
            self.egt = 400 + 5.5 * n1 + .65 * (temp - 15)
            self.settle_until = t + 1.5
        else:
            self.n2 += (demand - self.n2) * -math.expm1(-dt / .60)
            target = 400 + 5.5 * n1 + .65 * (temp - 15) + 1.2 * (self.n2 - demand)
            self.egt += (target - self.egt) * -math.expm1(-dt / .85)
        self.time = t
        expected_p3 = p * (1 + 12 * (self.n2 / 100) ** 2)
        if t < self.settle_until:
            return self._skip(t, "thermal_settling")
        if abs(n2 - self.n2) > 2 or abs(p3 / expected_p3 - 1) > .045:
            self.transients += 1
            return self._skip(t, "spool_or_pressure_mismatch")
        factor = (p / 101.325) / math.sqrt(theta)
        row = twin.observe(t, n1, fuel / factor, egt - self.egt + 400 + 5.5 * n1,
                           True, n1_check=check)
        if row is not None:
            row.update(predicted_n2=self.n2, predicted_egt=self.egt,
                       predicted_pressure_kpa=expected_p3, pressure_ratio=p3 / p)
        return row

    def _skip(self, t, reason):
        self.twin.advance_time(t)
        return self.twin.skip(reason)


def number(value):
    if value is None or not value.strip():
        return None
    try:
        return float(value)
    except ValueError:
        return None


def analyse_csv(path, reference=None, *, evidence=False, independent=False):
    if evidence:
        from live import Live
        from evidence import sample, audit
        raw_samples = []
    observer = Observer(reference)
    twin = observer.twin
    series = []
    counts = Counter()
    with open(path, newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames or []
        if len(set(fields)) != len(fields) or not REQUIRED.issubset(fields):
            raise ValueError("missing or duplicate CSV columns")
        calibration = [] if "tank_used_kg" in fields else None
        extended = bool(DYNAMIC.intersection(fields))
        if extended and not DYNAMIC.issubset(fields):
            raise ValueError("incomplete extended schema")
        if evidence:
            checked = Live(fields, independent=independent, reference=reference)
            decisions = []
        for i, raw in enumerate(reader, 2):
            if None in raw or raw["verdict"] not in ("PASS", "FAIL", "INDETERMINATE"):
                raise ValueError(f"invalid row or verdict at line {i}")
            t, n, f, e, ref = (number(raw.get(k)) for k in
                               ("time_s", "n1_pct", "fuel_kg_h", "egt_c", "n1_check_pct"))
            ok = raw["verdict"] == "PASS"
            if extended:
                extra = [number(raw[k]) for k in ("n2_pct", "inlet_c", "inlet_kpa", "compressor_kpa")]
                out = observer.step(t, n, f, e, ok, ref, *extra)
            else:
                out = twin.observe(t, n, f, e, ok, n1_check=ref)
            if evidence:
                decision = checked.push(raw)
                decision.pop("compute_us")
                if decision["status"] != "pending":
                    decisions.append(decision)
                mass = number(raw.get("tank_used_kg"))
                if "tank_used_kg" in fields and not finite(mass):
                    mass = float("inf")
                if "n1_check_pct" in fields and ref is None:
                    ref = float("inf")
                if calibration is not None and out and out.get("phase") == "calibration":
                    calibration.append((t, f, mass))
                if out and out.get("phase") == "watch":
                    scale = 1.
                    if extended:
                        scale = (extra[2] / 101.325) / math.sqrt((extra[1] + 273.15) / 288.15)
                    nominal = twin.k * (n / 100) ** 3 * scale
                    raw_samples.append(sample(t, n, out, nominal, ref, mass))
                else:
                    raw_samples.append(None)
            if out is None:
                out = {"phase": "skipped", "reason": twin.last_reason}
            counts[out.get("diagnosis", out["phase"])] += 1
            series.append({"line": i, "t": t if finite(t) else None, **out})
    result = dict(schema="chronogate.twin.review/1", source="unverified_csv",
                extended=extended, counts=dict(counts), summary=twin.finish(), series=series)
    if evidence:
        result["evidence"] = audit(series, raw_samples, calibration)
        result["evidence"]["role"] = "legacy_primary_fit_only"
        result["evidence"]["adjudication"] = dict(summary=checked.finish(), decisions=decisions,
                                                     latest_frame=decision if series else None,
                                                     last_evaluation=next((r for r in reversed(decisions)
                                                                           if "end_s" in r), None))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--independent-inventory", action="store_true",
                        help="enable evidence and assume a separate inventory instrument")
    parser.add_argument("--evidence", action="store_true", help="NumPy offline hypothesis comparison")
    parser.add_argument("csv", type=Path)
    parser.add_argument("--reference", type=Path, help="reviewed simulation profile JSON")
    parser.add_argument("-o", required=True, type=Path)
    args = parser.parse_args()
    if args.o.resolve() in {p.resolve() for p in (args.csv, args.reference) if p}:
        parser.error("use a separate output")
    try:
        ref = None
        if args.reference:
            obj = json.loads(args.reference.read_text(encoding="utf-8"))
            if not isinstance(obj, dict) or set(obj) != {"fuel_k", "egt_offset", "revision"}:
                raise ValueError("missing or extra reference keys")
            ref = Reference(**obj)
        result = analyse_csv(args.csv, ref, evidence=args.evidence or args.independent_inventory,
                             independent=args.independent_inventory)
        args.o.write_text(json.dumps(result, indent=2, allow_nan=False), encoding="utf-8")
        if "evidence" in result:
            print(json.dumps(result["evidence"]["adjudication"]["latest_frame"], indent=2))
        else:
            print(json.dumps(result["summary"], indent=2))
    except (ValueError, OSError, TypeError, csv.Error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()

