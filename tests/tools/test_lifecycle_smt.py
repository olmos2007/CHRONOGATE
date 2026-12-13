#!/usr/bin/env python3
"""V3.3 B5: bounded SMT model of the member drop rule (defect N32-01).

    test_lifecycle_smt.py [DRIVER]

Abstraction: one member with tolerance tau, W windows and S samples of that member, every event at
its own integer position. Window w opens at o_w (reference r_w) and closes at x_w > o_w; sample s
arrives at a_s. Memory is unbounded and there is no retention, so the only way a sample can be lost
is the SILENT drop of the rule under test - which never leaves a ledger entry, so the window stays
COMPLETE. References are admitted as by the monitor: r_w > c(o_w), c(p) = the largest reference
closed before p; equal references never coexist.

  rule V3.2  drop iff some window closed before a_s, t_s <= H(a_s) = max closed (r + tau), and no
             open window is within tau of t_s;
  rule V3.3  drop iff some window closed before a_s, t_s + tau <= c(a_s), and no open window is within
             tau of t_s (EXCLUDED, docs/protocol.md "Sample lifecycle").

Violation: a window w and a dropped sample s with a_s < x_w, |t_s - r_w| <= tau, strictly nearer to
r_w than every kept sample that arrived before x_w: the COMPLETE window differs from the ideal.

Expected: SAT for V3.2 (a concrete N32-01 counterexample), UNSAT for V3.3 for every bound up to
W = S = 4 under ANY closing schedule. The V3.2 counterexample is found under a concretisable schedule
(every window closes by TIMEOUT, x_w = o_w + T) and, when DRIVER is given, replayed through the C
core and checked against the ideal reference model: the current core must keep the sample.
Exit 77 (skipped) if z3 is not installed."""
import os
import subprocess
import sys

try:
    import z3
except ImportError:
    print("z3-solver not installed: skipped")
    sys.exit(77)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lifecycle_reference as lr  # noqa: E402

failures = 0


def expect(cond, what):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    failures += not cond


def zabs(x):
    return z3.If(x >= 0, x, -x)


def build(rule, W, S, timed):
    s = z3.Solver()
    tau = z3.Int("tau")
    r = [z3.Int(f"r{w}") for w in range(W)]
    o = [z3.Int(f"o{w}") for w in range(W)]
    x = [z3.Int(f"x{w}") for w in range(W)]
    t = [z3.Int(f"t{i}") for i in range(S)]
    a = [z3.Int(f"a{i}") for i in range(S)]
    T = z3.Int("T")
    s.add(tau >= 1, tau <= 100)
    for v in r + t:
        s.add(v >= 0, v <= 1000)
    for v in o + x + a:
        s.add(v >= 0, v <= 100)
    s.add(z3.Distinct(*(o + x + a)))
    for w in range(W):
        s.add(o[w] < x[w])
        if timed:
            s.add(x[w] == o[w] + T)
        # admission: above every reference closed before it opens; never equal to an open one
        for v in range(W):
            if v != w:
                s.add(z3.Implies(x[v] < o[w], r[w] > r[v]))
                s.add(r[w] != r[v])
    if timed:
        s.add(T >= 1)

    def closed_before(v, p):
        return x[v] < p

    def pending_at(v, p):
        return z3.And(o[v] < p, p < x[v])

    drop = []
    for i in range(S):
        needed = z3.Or([z3.And(pending_at(v, a[i]), zabs(t[i] - r[v]) <= tau) for v in range(W)])
        if rule == "v32":
            late = z3.Or([z3.And(closed_before(v, a[i]), t[i] <= r[v] + tau) for v in range(W)])
        else:
            late = z3.Or([z3.And(closed_before(v, a[i]), t[i] + tau <= r[v]) for v in range(W)])
        drop.append(z3.And(late, z3.Not(needed)))
    viol = []
    for w in range(W):
        for i in range(S):
            better_kept = z3.Or([z3.And(z3.Not(drop[j]), a[j] < x[w], zabs(t[j] - r[w]) <= zabs(t[i] - r[w]))
                                 for j in range(S) if j != i])
            viol.append(z3.And(a[i] < x[w], zabs(t[i] - r[w]) <= tau, drop[i], z3.Not(better_kept)))
    s.add(z3.Or(viol))
    return s, (tau, r, o, x, t, a, T)


def counterexample_case(model, vars_, W, S):
    """Concrete trace: one batch per position; windows close by TIMEOUT (no watermark ever passes)."""
    tau, r, o, x, t, a, T = vars_
    ev = lambda v: model.eval(v, model_completion=True).as_long()
    tau_v, T_v = ev(tau), ev(T)
    base = 1000
    batches = {}
    for w in range(W):
        batches.setdefault(ev(o[w]), []).append(("R", ev(r[w]), 0))
        batches.setdefault(ev(x[w]), [])            # an empty batch whose expire() closes the window
    for i in range(S):
        batches.setdefault(ev(a[i]), []).append(("M", 2, ev(t[i]), 0))
    case = {"tau": [1, tau_v], "lat": [10**9, 10**9], "ret": [10**12, 10**12], "ref_lat": 0,
            "timeout": T_v, "max_skew": 10**6, "reclaim": 0,
            "batches": [(base + p, ops) for p, ops in sorted(batches.items())],
            "final": [(base + 200, 1)]}
    return case


def main():
    driver = sys.argv[1] if len(sys.argv) > 1 else None
    s, vars_ = build("v32", 2, 1, timed=True)
    res = s.check()
    expect(res == z3.sat, "V3.2 rule, 2 windows, 1 sample, TIMEOUT schedule: counterexample exists (SAT)")
    if res == z3.sat:
        m = s.model()
        tau, r, o, x, t, a, T = vars_
        ev = lambda v: m.eval(v, model_completion=True).as_long()
        print("     counterexample: tau=%d T=%d windows %s sample t=%d arrives at %d" % (
            ev(tau), ev(T), [(ev(r[w]), ev(o[w]), ev(x[w])) for w in range(2)], ev(t[0]), ev(a[0])))
        case = counterexample_case(m, vars_, 2, 1)
        print("     trace:\n       " + lr.trace(case).strip().replace("\n", "\n       "))
        if driver:
            out = subprocess.run([driver], input=lr.trace(case), capture_output=True, text=True)
            parsed = lr.parse_driver(out.stdout)
            ok = out.returncode == 0 and len(parsed) == 1
            problems = lr.compare(parsed[0][0], lr.run_model(case))[0] if ok else ["driver failed"]
            expect(ok and not problems, "the V3.2 counterexample replayed on the C core equals the ideal model"
                   + ("" if not problems else ": " + "; ".join(problems)))
    open_cases = []
    for W in range(1, 5):
        for S in range(1, 5):
            res = build("v33", W, S, timed=False)[0].check()
            if res != z3.unsat:
                open_cases.append(f"W={W} S={S}: {res}")
    expect(not open_cases, "V3.3 rule: no counterexample for W, S <= 4 under any closing schedule (UNSAT)"
           + ("" if not open_cases else ": " + ", ".join(open_cases)))
    res = build("v32", 3, 3, timed=False)[0].check()
    expect(res == z3.sat, "V3.2 rule W=3 S=3, any schedule: SAT (the property is not vacuous)")
    print(f"lifecycle SMT: {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
