"""SMT oracle (Z3) for the exact skew bounds of a closed window, over the full uint64 range.

Enumeration (test_alignment_oracle.py) covers small intervals exhaustively. Here the intervals are
up to 2^33 wide and sit at both ends of the uint64 range, where only a solver can explore every
admissible true time. The model is the DEFINITION, in mathematical integers:
    t_i in [max(0, n_i - u_i), min(2^64 - 1, n_i + u_i)]
    U = max over t of (max_i t_i - min_i t_i),  L = min over t of the same.
Integer arithmetic (not bit-vectors) is deliberate: C overflow would show up as a disagreement.
Every result records its status: the optimum must be proven (sat + bounded objective), otherwise
the case FAILS - an UNKNOWN from the solver is never taken as agreement.

Optional dependency: without z3 the test exits 77 (CTest SKIP_RETURN_CODE), never PASS.
"""
import random
import subprocess
import sys

try:
    import z3
except ImportError:  # pragma: no cover - exercised only where z3 is absent
    print('SKIPPED: z3-solver not installed (pip install z3-solver)')
    sys.exit(77)

U64 = 2**64 - 1
U32 = 2**32 - 1
rng = random.Random(20261212)


def select(ref, unc, tol, samples):
    chosen = [(ref, unc)]
    for member in range(2):
        cands = [(t, u) for m, t, u in samples if m == member and abs(t - ref) <= tol]
        if cands:
            chosen.append(min(cands, key=lambda x: (abs(x[0] - ref), x[0], x[1])))
    return chosen


def optimum(intervals, maximize):
    opt = z3.Optimize()
    opt.set('timeout', 10000)
    ts = [z3.Int(f't{i}') for i in range(len(intervals))]
    hi, lo = z3.Int('hi'), z3.Int('lo')
    for t, (a, b) in zip(ts, intervals):
        opt.add(t >= a, t <= b, hi >= t, lo <= t)
    if maximize:
        opt.add(z3.Or([hi == t for t in ts]), z3.Or([lo == t for t in ts]))
        handle = opt.maximize(hi - lo)
    else:
        handle = opt.minimize(hi - lo)
    result = opt.check()
    if result != z3.sat:
        raise AssertionError(f'solver result {result} for {intervals}: no proof, case fails')
    value = handle.value()
    if not z3.is_int_value(value):
        raise AssertionError(f'unbounded or symbolic optimum {value}')
    return value.as_long()


def gen_case():
    ref = rng.choice([0, 1, 2**32, 2**63, U64 - 2**34, U64 - 1, U64, rng.randrange(U64)])
    def near(x):
        return max(0, min(U64, x + rng.randrange(-2**33, 2**33)))
    samples = [(rng.randrange(2), near(ref), rng.choice([0, 1, U32, rng.randrange(U32)]))
               for _ in range(rng.randrange(1, 6))]
    return (ref, rng.choice([0, U32, rng.randrange(U32)]), rng.choice([2**34, U64]),
            rng.choice([0, 2**32, 2**33, 2**34, U64]), samples)


cases = [gen_case() for _ in range(300)]
cases.append((U64, U32, U64, 0, [(0, U64, U32), (1, U64 - U32, U32)]))
cases.append((0, U32, U64, 0, [(0, 0, U32), (1, U32, U32)]))
text = ''.join(f'{r} {u} {t} {l} {len(s)}\n' + ''.join(f'{m} {v} {w}\n' for m, v, w in s)
               for r, u, t, l, s in cases)
p = subprocess.run([sys.argv[1]], input=text, text=True, capture_output=True, timeout=120)
assert p.returncode == 0, (p.returncode, p.stderr[:2000])
rows = p.stdout.splitlines()
assert len(rows) == len(cases), (len(rows), len(cases))
proved = 0
for i, (case, row) in enumerate(zip(cases, rows)):
    ref, unc, tol, limit, samples = case
    chosen = select(ref, unc, tol, samples)
    actual = tuple(map(int, row.split()))
    if len(chosen) < 3:
        assert actual[0] == 3, (i, case, actual)
        continue
    iv = [(max(0, t - u), min(U64, t + u)) for t, u in chosen]
    lower, upper = optimum(iv, False), optimum(iv, True)
    status = 1 if lower > limit else 2 if upper > limit else 0
    nominal = max(t for t, _ in chosen) - min(t for t, _ in chosen)
    assert actual == (status, 1, 2, 1, nominal, lower, upper), (i, case, actual, (lower, upper))
    proved += 2
print(f'{len(cases)} cases, {proved} optima proven by Z3 {z3.get_version_string()}; C bounds equal on all')
