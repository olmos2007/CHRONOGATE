#!/usr/bin/env python3
"""V3.3 stage F1: interval clock calibration (core/cg_calib.c).

    test_calib.py CALIB_DRIVER CALIB_DRIVER_SMALL   (the second built with a 4-vertex bound)

Fixed in advance:
  1. soundness: for random true offsets, drifts within the declared bound and latencies within the
     declared bounds, the true capture time of every sample and of future stamps (holdover) lies in
     the C interval, for 300 traces;
  2. tightness: on short traces the C interval equals an exact rational LP over every constraint
     (independent: vertex enumeration with fractions) within 4 ns per side (1 ns outward slack per constraint); after outward
     simplification it only contains it;
  3. measurable benefit: the half-width shrinks with samples, from the latency spread to well below it;
  4. statuses: UNCALIBRATED -> TRACKING -> HOLDOVER -> INVALID with idle time; a clock step and a
     counter going backwards are INVALID; the polygon stays within its vertex bound on long traces.
"""
import random
import subprocess
import sys
from fractions import Fraction as Q

DRIVER, SMALL = sys.argv[1], sys.argv[2]
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail)[:2000])


def drive(lines, driver=None):
    p = subprocess.run([driver or DRIVER], input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=60)
    assert p.returncode == 0, p.stderr
    return p.stdout.split("\n")


def trace(rng, n, ppm=50, lmin=1_000_000, lmax=3_000_000, period_ticks=10_000, step_at=None):
    """Ticks of 1 us; true capture(raw) = C0 + (1 + e) * (raw - raw0) * 1000 ns."""
    e = Q(rng.randint(-ppm * 1000, ppm * 1000), 10**9)       # within the bound, exact
    raw0 = rng.randint(0, 10**9)
    c0 = Q(rng.randint(10**9, 10**12))
    samples = []
    raw = raw0
    for i in range(n):
        if i:
            raw += rng.randint(period_ticks // 2, period_ticks * 2)
        cap = c0 + (1 + e) * (raw - raw0) * 1000
        if step_at is not None and i >= step_at:
            cap += 50_000_000                                   # the source clock stepped by 50 ms
        lo = -(-(cap + lmin).numerator // (cap + lmin).denominator)
        hi = (cap + lmax).numerator // (cap + lmax).denominator
        samples.append((raw, rng.randint(lo, hi), cap))
    truth = lambda r: c0 + (1 + e) * (r - raw0) * 1000          # noqa: E731
    return samples, truth, (1000, 1, lmin, lmax, ppm)


def header(params, target=100_000, hold=1_000_000_000, maxhold=10_000_000_000):
    num, den, lmin, lmax, ppm = params
    return f"P {num} {den} {lmin} {lmax} {ppm} {target} {hold} {maxhold}"


def exact_interval(samples, params, x_raw):
    """Exact LP: min / max of (1 + e) x + b over all constraints, by vertex enumeration."""
    num, den, lmin, lmax, ppm = params
    raw0, arr0 = samples[0][0], samples[0][1]
    cons = [(Q(1), Q(0), Q(ppm, 10**6)), (Q(-1), Q(0), Q(ppm, 10**6))]   # +-e <= ppm
    for raw, arr, _ in samples:
        x = Q(raw - raw0) * num / den
        y = Q(arr - arr0)
        cons.append((x, Q(1), y - lmin - x))
        cons.append((-x, Q(-1), -(y - lmax - x)))
    X = Q(x_raw - raw0) * num / den
    best = None
    for i in range(len(cons)):
        for j in range(i + 1, len(cons)):
            a1, b1, r1 = cons[i]
            a2, b2, r2 = cons[j]
            det = a1 * b2 - a2 * b1
            if det == 0:
                continue
            e = (r1 * b2 - r2 * b1) / det
            b = (a1 * r2 - a2 * r1) / det
            if all(a * e + bc * b <= r for a, bc, r in cons):
                v = (1 + e) * X + b
                best = (v, v) if best is None else (min(best[0], v), max(best[1], v))
    return best[0] + arr0, best[1] + arr0


rng = random.Random(20261213)

# 1. soundness
bad, widths = [], {2: [], 10: [], 100: []}
for case in range(300):
    n = rng.choice([2, 10, 100])
    samples, truth, params = trace(rng, n)
    lines = [header(params)] + [f"A {r} {a}" for r, a, _ in samples]
    queries = [r for r, _, _ in samples] + [samples[-1][0] + k * 100_000 for k in (1, 10, 100)]
    lines += [f"M {q}" for q in queries]
    out = [l for l in drive(lines) if l.startswith("M ")]
    for q, line in zip(queries, out):
        if line == "M -":
            bad.append((case, q, "no interval"))
            continue
        lo, hi = map(int, line.split()[1:])
        t = truth(q)
        if not lo <= t <= hi:
            bad.append((case, n, q, lo, float(t), hi))
    lo, hi = map(int, out[len(samples) - 1].split()[1:])
    widths[n].append((hi - lo) / 2)
expect(not bad, "300 traces: the true capture time is inside the C interval for every sample and 3 future stamps", bad[:3])
med = {n: sorted(w)[len(w) // 2] for n, w in widths.items()}
expect(med[2] > med[10] > med[100] and med[100] < 300_000,
       f"half-width shrinks with samples (median, ns): {dict((k, int(v)) for k, v in med.items())} "
       f"against a latency spread of 1,000,000 ns")

# 2. tightness against the exact LP
tight_bad, wider = [], 0
for case in range(40):
    samples, truth, params = trace(rng, rng.randint(2, 12))
    q = samples[-1][0] + rng.randint(0, 50_000)
    out = drive([header(params)] + [f"A {r} {a}" for r, a, _ in samples] + [f"M {q}", "V"])
    lo, hi = map(int, [l for l in out if l.startswith("M ")][0].split()[1:])
    simp = int([l for l in out if l.startswith("V ")][0].split()[2])
    elo, ehi = exact_interval(samples, params, q)
    if not (lo <= elo and ehi <= hi):
        tight_bad.append(("not containing", case, lo, float(elo), float(ehi), hi))
    elif simp == 0 and (elo - lo > 4 or hi - ehi > 4):
        tight_bad.append(("too wide", case, lo, float(elo), float(ehi), hi))
    wider += simp > 0
expect(not tight_bad, f"40 short traces: C interval == exact rational LP within 4 ns (slack 1 ns per constraint) ({wider} simplified, containing only)", tight_bad[:3])

# 3 + 4. statuses
samples, truth, params = trace(rng, 60, period_ticks=10_000)
last = samples[-1][1]
out = drive([header(params, target=200_000)] + [f"A {r} {a}" for r, a, _ in samples[:1]]
            + [f"A {r} {a}" for r, a, _ in samples[1:]]
            + [f"S {last}", f"S {last + 2_000_000_000}", f"S {last + 20_000_000_000}", "V"])
st = [l.split()[1] for l in out if l.startswith(("A ", "S "))]
expect(st[0] == "UNCALIBRATED" and "TRACKING" in st[:60], f"UNCALIBRATED first, then TRACKING ({st[:3]} ... {st[59]})")
expect(st[60:63] == ["TRACKING", "HOLDOVER", "INVALID"], f"idle: TRACKING -> HOLDOVER -> INVALID ({st[60:63]})")
samples, truth, params = trace(rng, 40, step_at=30)
out = drive([header(params)] + [f"A {r} {a}" for r, a, _ in samples])
st = [l.split()[1] for l in out if l.startswith("A ")]
expect(st[29] != "INVALID" and st[-1] == "INVALID", f"a 50 ms clock step is INVALID (sample 30: {st[30]})")
samples, truth, params = trace(rng, 5)
out = drive([header(params)] + [f"A {r} {a}" for r, a, _ in samples] + [f"A {samples[2][0]} {samples[-1][1] + 1}"])
expect(out[-2].split()[1] == "INVALID", "a counter that goes backwards is INVALID")
samples, truth, params = trace(rng, 3000, period_ticks=3000)
out = drive([header(params)] + [f"A {r} {a}" for r, a, _ in samples] + [f"M {samples[-1][0]}", "V"])
v = [l for l in out if l.startswith("V ")][0].split()
lo, hi = map(int, [l for l in out if l.startswith("M ")][0].split()[1:])
expect(int(v[1]) <= 24 and lo <= truth(samples[-1][0]) <= hi,
       f"3000 samples: {v[1]} vertices (bound 24), {v[2]} outward simplifications, truth inside, half-width {(hi - lo) // 2} ns")
# outward simplification (4-vertex build): still sound, only wider
bad, simplified, wider = [], 0, []
for case in range(100):
    samples, truth, params = trace(rng, rng.randint(5, 60), lmin=1_000_000, lmax=1_000_100, period_ticks=rng.choice([100, 10000]))
    q = [samples[-1][0], samples[-1][0] + 500_000]
    lines = [header(params)] + [f"A {r} {a}" for r, a, _ in samples] + [f"M {x}" for x in q] + ["V"]
    small, full = drive(lines, SMALL), drive(lines)
    simplified += int([l for l in small if l.startswith("V ")][0].split()[2]) > 0
    for x, ls, lf in zip(q, [l for l in small if l.startswith("M ")], [l for l in full if l.startswith("M ")]):
        slo, shi = map(int, ls.split()[1:])
        flo, fhi = map(int, lf.split()[1:])
        if not (slo <= truth(x) <= shi and slo <= flo + 1 and fhi <= shi + 1):
            bad.append((case, x, slo, flo, float(truth(x)), fhi, shi))
        wider.append((shi - slo) - (fhi - flo))
expect(not bad and simplified > 50, f"4-vertex build: {simplified}/100 traces simplified, truth always inside, interval contains "
       f"the full one (median widening {sorted(wider)[len(wider) // 2]} ns)", bad[:3])
expect(drive(["P 1000 1 5 4 50 1 1 1"])[0] == "P -1", "inconsistent parameters refused (lat_min > lat_max)")

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
