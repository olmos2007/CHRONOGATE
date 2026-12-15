"""Bounded, causal host observer. Read CSV from stdin and flush one JSON object per row.
The input supplies timing verdicts. This program does not certify them.
"""
import argparse
import csv
import json
import math
import sys
from collections import Counter, deque
from contextlib import nullcontext
from pathlib import Path
from time import perf_counter_ns

from engine_stream import DYNAMIC, REQUIRED, Observer, number
from engine_health import finite
from evidence import sample, assess, validate_meter

METER = "tank_used_kg"
WITNESS = "inventory_used_kg"
SPEED = "n1_check_pct"
PERIOD = .05
SIZE = 81
EVERY = 10


def reject(reason):
    return dict(status="insufficient_evidence", reason=reason, loss_pct=None)


def reconcile(rows, trusted):
    """Use a mass budget for every half second. Never silently choose one counter."""
    samples = [r[0] for r in rows]
    audit = assess(samples)
    label = audit["status"]
    result = dict(status=label, reason=audit.get("reason"), loss_pct=None,
                  primary_fit=label, margin=audit.get("margin"),
                  start_s=samples[0][0], end_s=samples[-1][0])
    if label == "insufficient_evidence":
        return result
    present = rows[0][1] is not None
    if present:
        offsets = [r[1] - r[0][6] for r in rows]
        if max(offsets) - min(offsets) < 1e-10:
            result.update(status="ambiguous", reason="duplicate_inventory")
            return result
        # Both measurements are differences of cumulative mass; this is
        # invariant to their initial values. A whole-window sum can hide
        # two opposite shifts, so compare all eight subintervals too.
        errors = []
        for i in range(0, SIZE-1, 10):
            tank = samples[i+10][6] - samples[i][6]
            inventory = rows[i+10][1] - rows[i][1]
            if min(tank, inventory) <= 0:
                return reject("mass_not_increasing")
            errors.append(tank / inventory - 1)
        result["block_error_pct"] = [round(e * 100, 5) for e in errors]
        result["mass_difference_pct"] = 100 * ((samples[-1][6]-samples[0][6]) /
                                                (rows[-1][1]-rows[0][1]) - 1)
        if max(map(abs, errors)) > .015 or abs(result["mass_difference_pct"]) > 1.0:
            result.update(status="counter_conflict", reason="independent_mass_disagrees")
            return result
    if label in ("loss", "loss_and_n1"):
        if not present or trusted is not True:
            result.update(status="ambiguous", reason="inventory_untrusted" if present else "inventory_missing")
        else:
            # Agreement is necessary, but a shared failure may still alias
            # the same trace. Never emit an unconditional physical diagnosis.
            result.update(status="conditional_" + label, reason="assumes_independent_inventory",
                          loss_pct=audit["loss_pct"])
    return result


class Live:
    """One instance per engine and boot. No historical stream is stored."""

    def __init__(self, fields, *, independent=False, reference=None):
        if type(independent) is not bool:
            raise TypeError("independent must be an explicit boolean")
        fields = list(fields)
        self.fields = set(fields)
        if len(fields) != len(self.fields) or not REQUIRED <= self.fields:
            raise ValueError("missing or duplicate CSV columns")
        self.extended = bool(DYNAMIC & self.fields)
        if self.extended and not DYNAMIC <= self.fields:
            raise ValueError("incomplete extended schema")
        if WITNESS in self.fields and METER not in self.fields:
            raise ValueError("inventory requires a primary counter")
        if independent and WITNESS not in self.fields:
            raise ValueError("independent inventory requested, column missing")
        self.independent = independent
        self.observer = Observer(reference, alarm_limit=32)
        self.twin = self.observer.twin
        self.cal = {k: [] for k in (METER, WITNESS) if k in self.fields}
        self.checks = None
        self.last_mass = {}
        self.window = deque(maxlen=SIZE)
        self.frames = self.evaluations = self.since = self.missing = 0
        self.fault = None
        self.events = Counter()
        self.last_t = None
        self.closed = False

    def _break(self, reason):
        self.window.clear()
        self.since = 0
        return reject(reason)

    def _counter(self, t, key, mass, nominal):
        if not finite(mass) or mass < 0:
            return "invalid_counter"
        prior = self.last_mass.get(key)
        self.last_mass[key] = (t, mass, nominal)
        if prior is None:
            return None
        dt = t - prior[0]
        diff = mass - prior[1]
        if diff < 0:
            self.fault = "counter_reset_new_session_required"
            return self.fault
        if dt <= .055 and nominal and prior[2]:
            expected = dt * (nominal + prior[2]) / 7200
            if not .4 * expected < diff < 2 * expected:
                return "counter_resolution_or_jump"
        return None

    def _step(self, raw):
        if set(raw) != self.fields or raw.get("verdict") not in ("PASS", "FAIL", "INDETERMINATE"):
            raise ValueError("malformed record or verdict")
        t, n, ff, egt, ref = (number(raw.get(k)) for k in
                              ("time_s", "n1_pct", "fuel_kg_h", "egt_c", SPEED))
        if not finite(t) or t < 0 or (self.last_t is not None and t <= self.last_t):
            self.twin.skip("invalid_time")
            return self._break("invalid_time")
        dt = t - self.last_t if self.last_t is not None else 0.
        gap = self.last_t is not None and abs(dt-PERIOD) > .005
        if gap:
            self.missing += max(0, round(dt / PERIOD) - 1)
        self.last_t = t
        if t >= 10 and self.checks is None:
            self.checks = {k: validate_meter(v) for k, v in self.cal.items()}
            if any(r["state"] != "accepted" for r in self.checks.values()):
                self.fault = "counter_calibration"
        ok = raw["verdict"] == "PASS"
        if SPEED in self.fields and ref is None:
            ref = float("nan")
        if self.extended:
            extra = [number(raw[k]) for k in ("n2_pct", "inlet_c", "inlet_kpa", "compressor_kpa")]
            out = self.observer.step(t, n, ff, egt, ok, ref, *extra)
        else:
            out = self.twin.observe(t, n, ff, egt, ok, n1_check=ref)
        if out is None:
            return self._break(self.twin.last_reason)
        scale = 1.
        if self.extended:
            scale = extra[2] / 101.325 / math.sqrt((extra[1]+273.15)/288.15)
        nominal = self.twin.k * (n/100)**3 * scale
        masses = {k: number(raw.get(k)) for k in self.cal}
        for key, mass in masses.items():
            reason = self._counter(t, key, mass, nominal)
            if reason:
                if t < 10:
                    self.fault = "invalid_counter_calibration"
                return self._break(reason)
        if self.fault:
            return self._break(self.fault)
        if out["phase"] == "calibration":
            for k, mass in masses.items():
                self.cal[k].append((t, ff, mass))
            return dict(status="calibrating", loss_pct=None)
        if gap:
            self._break("cadence")
        self.window.append((sample(t, n, out, nominal, ref, masses.get(METER)), masses.get(WITNESS)))
        if gap:
            return reject("cadence")
        if len(self.window) < SIZE:
            return reject("coverage")
        if self.since:
            self.since -= 1
            return dict(status="pending", loss_pct=None)
        self.since = EVERY - 1
        self.evaluations += 1
        return reconcile(list(self.window), self.independent)

    def push(self, raw):
        if self.closed:
            raise RuntimeError("new session required")
        start = perf_counter_ns()
        self.frames += 1
        result = self._step(raw)
        self.events[result["status"]] += 1
        t = number(raw.get("time_s"))
        warning = bool(self.twin.alarms and self.twin.alarms[-1][1] is None)
        return dict(frame=self.frames, time_s=t if finite(t) else None,
                    fast_warning=warning if self.twin.last_reason is None else None,
                    history=len(self.window), **result, compute_us=(perf_counter_ns()-start)//1000)

    def finish(self):
        self.closed = True
        summary = self.twin.finish()
        return dict(schema="chronogate.live/1", frames=self.frames, evaluations=self.evaluations,
                    expected_missing=self.missing, events=dict(self.events), fault=self.fault,
                    inventory_assumed_independent=self.independent,
                    counter_calibration=self.checks, calibration=summary["calibration"],
                    skips=summary["reasons"], first_fast_warning_s=summary["first_warning_s"],
                    alarms_evicted=self.twin.alarms_evicted)


def timed_lines(fd, timeout):
    """CLI only. Bounded read-ahead. No buffered stdin lock on timeout."""
    import os
    from queue import Queue, Empty
    from threading import Thread
    q = Queue(maxsize=2)

    def pump():
        try:
            buf = b""
            while True:
                chunk = os.read(fd, 4096)
                if not chunk:
                    if buf:
                        q.put(buf)
                    q.put(None)
                    break
                *lines, buf = (buf + chunk).split(b"\n")
                if len(buf) > 4096:
                    raise ValueError("CSV record too long")
                for line in lines:
                    if len(line) > 4096:
                        raise ValueError("CSV record too long")
                    q.put(line + b"\n")
        except Exception as exc:
            q.put(exc)

    Thread(target=pump, daemon=True).start()
    while True:
        try:
            value = q.get(timeout=timeout)
        except Empty as exc:
            raise TimeoutError("input stalled; start a new session") from exc
        if value is None:
            break
        if isinstance(value, Exception):
            raise value
        yield value.decode("utf-8-sig")


def run(stream, output, independent=False):
    reader = csv.DictReader(stream, strict=True)
    live = Live(reader.fieldnames or [], independent=independent)
    for row in reader:
        item = live.push(row)
        print(json.dumps(item, allow_nan=False, separators=(",", ":")), file=output, flush=True)
    if not live.frames:
        raise ValueError("no telemetry")
    return live.finish()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout-s", type=float, default=0.,
                        help="stdin silence limit in seconds; zero disables it")
    parser.add_argument("input", nargs="?", default="-")
    parser.add_argument("--independent-inventory", action="store_true",
                        help="explicitly assume a separate, independent inventory instrument")
    parser.add_argument("-o", "--output", default="-")
    args = parser.parse_args()
    if not 0 <= args.timeout_s <= 86400 or (args.timeout_s and args.input != "-"):
        parser.error("use --timeout-s 0..86400 for stdin only")
    if args.input != "-" and args.output != "-" and Path(args.input).resolve() == Path(args.output).resolve():
        parser.error("output would overwrite input")
    try:
        with (nullcontext(sys.stdin) if args.input == "-" else
              open(args.input, encoding="utf-8-sig", newline="")) as src, (
              nullcontext(sys.stdout) if args.output == "-" else
              open(args.output, "w", encoding="utf-8")) as dest:
            stream = timed_lines(sys.stdin.fileno(), args.timeout_s) if args.timeout_s else src
            try:
                summary = run(stream, dest, args.independent_inventory)
            except (ValueError, csv.Error, TimeoutError) as exc:
                reason = "input_timeout" if isinstance(exc, TimeoutError) else "invalid_stream"
                print(json.dumps(dict(event="session_invalid", **reject(reason))), file=dest, flush=True)
                raise
        print(json.dumps(summary, allow_nan=False), file=sys.stderr)
    except (ValueError, csv.Error, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()

