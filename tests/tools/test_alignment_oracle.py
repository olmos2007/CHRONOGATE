"""Independent small-case oracle for nominal selection and exact interval skew bounds (V3.3).

The oracle implements the SPECIFICATION, not the C algorithm:
  * selection: for every member the sample with minimal |t - ref| <= tolerance; ties -> earlier
    nominal time, then lower declared uncertainty (README "Time model");
  * every selected sample's true time lies in [max(0, t-u), min(2^64-1, t+u)];
  * the skew bounds are the minimum and the maximum of (max - min) over ALL admissible integer true
    times, found by enumerating them. No closed-form bound formula appears in this file.

It never reads Monitor logs, never calls C selection code and never uses the simulator. A mutation
check at the end proves the enumeration has the power to detect the V3.2 self-pair formula.
"""
import itertools
import random
import subprocess
import sys

U64 = 2**64 - 1
rng = random.Random(32026)


def admissible(t, u):
    return max(0, t - u), min(U64, t + u)


def enumerate_bounds(intervals):
    """Minimum and maximum of max(T) - min(T) over every integer vector T in the box."""
    lo_best, hi_best = None, None
    for times in itertools.product(*[range(lo, hi + 1) for lo, hi in intervals]):
        spread = max(times) - min(times)
        lo_best = spread if lo_best is None or spread < lo_best else lo_best
        hi_best = spread if hi_best is None or spread > hi_best else hi_best
    return lo_best, hi_best


def select(case):
    ref, unc, tol, _limit, samples = case
    chosen = [(ref, unc)]
    for member in range(2):
        candidates = [(t, u) for m, t, u in samples if m == member and abs(t - ref) <= tol]
        if candidates:
            chosen.append(min(candidates, key=lambda x: (abs(x[0] - ref), x[0], x[1])))
    return chosen


def expected(case):
    limit = case[3]
    chosen = select(case)
    if len(chosen) < 3:
        return (3, 1, len(chosen) - 1, 0, 0, 0, 0)
    times = [t for t, _ in chosen]
    # Enumeration over offsets keeps huge timestamps cheap: shifting every interval by the same
    # constant changes no spread. Widths are small by construction (u < 10, or explicit cases).
    intervals = [admissible(t, u) for t, u in chosen]
    base = min(lo for lo, _ in intervals)
    lower, upper = enumerate_bounds([(lo - base, hi - base) for lo, hi in intervals])
    status = 1 if lower > limit else 2 if upper > limit else 0
    return (status, 1, 2, 1, max(times) - min(times), lower, upper)


def v32_formula(case):
    """The V3.2 bound (self pairs included). Used only by the mutation check below."""
    chosen = select(case)
    if len(chosen) < 3:
        return None
    iv = [admissible(t, u) for t, u in chosen]
    return max(a[1] - b[0] for a in iv for b in iv)


cases = [(50, 0, 10, 5, [(0, 50, 0), (0, 50, 20), (1, 50, 0)])]
# Roadmap section 3 acceptance example: t = 1000, u = [0, 100, 0], M = 150 -> U = 100, OK.
cases.append((1000, 0, 10, 150, [(0, 1000, 100), (1, 1000, 0)]))
cases.append((1000, 0, 10, 99, [(0, 1000, 100), (1, 1000, 0)]))    # U = 100 > 99 >= L = 0
cases.append((1000, 0, 10, 100, [(0, 1000, 100), (1, 1000, 0)]))   # exact threshold: OK
# Exhaustive discrete cases for one sample per member, with uncertainty and threshold boundaries.
for a in range(3):
    for b in range(3):
        for ua in range(3):
            for ub in range(3):
                for limit in range(3):
                    cases.append((1, 1, 1, limit, [(0, a, ua), (1, b, ub)]))
for _ in range(2000):
    ref = rng.choice([0, 1, 50, 100, U64 - 1, U64])
    samples = [(rng.randrange(2), max(0, min(U64, ref + rng.randrange(-12, 13))), rng.randrange(10))
               for _ in range(rng.randrange(13))]
    case = (ref, rng.randrange(10), rng.randrange(13), rng.randrange(22), samples)
    cases.append(case)
    cases.append((*case[:4], list(reversed(samples))))

text = ''.join(f'{r} {u} {t} {l} {len(s)}\n' + ''.join(f'{m} {v} {w}\n' for m, v, w in s)
               for r, u, t, l, s in cases)
p = subprocess.run([sys.argv[1]], input=text, text=True, capture_output=True, timeout=60)
assert p.returncode == 0, (p.returncode, p.stderr[:2000])
rows = p.stdout.splitlines()
assert len(rows) == len(cases), (len(rows), len(cases))
complete = 0
for i, (case, row) in enumerate(zip(cases, rows)):
    actual = tuple(map(int, row.split()))
    want = expected(case)
    assert actual == want, (i, case, actual, want)
    complete += want[0] != 3

# Mutation check: the oracle must be able to detect the V3.2 formula, otherwise agreement would
# prove nothing (vacuity).
detected = sum(1 for case in cases
               if v32_formula(case) is not None and v32_formula(case) != expected(case)[6])
assert detected > 0, 'oracle cannot distinguish the V3.2 self-pair upper bound'
print(f'{len(cases)} cases ({complete} with all members matched): selection, exact skew bounds by '
      f'enumeration of true times and terminal deadline matched; V3.2 formula detected in {detected} cases')
