#!/usr/bin/env python3
"""V3.3 B5: differential test of the C alignment lifecycle against the ideal reference model
(tests/tools/lifecycle_reference.py), over randomly generated multi-window cases.

    test_lifecycle_reference.py DRIVER [cases] [seed]

Fails if, in any case, the C windows (ids, references, close reasons, close times) differ from the
model's, or a C window without the LOSS / CONTRACT evidence flag differs from the ideal result. It
also requires the property to be exercised: windows of every profile, flagged windows, and flagged
windows that really differ from the ideal (the flags are not vacuous)."""
import os
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lifecycle_reference as lr  # noqa: E402

DRIVER = sys.argv[1]
N = int(sys.argv[2]) if len(sys.argv) > 2 else 1000
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 20261213
PROFILES = ("late", "retention", "capacity", "contract", "n32")


def main():
    rng = random.Random(SEED)
    cases = [lr.random_case(rng, PROFILES[i % len(PROFILES)]) for i in range(N)]
    out = subprocess.run([DRIVER], input="".join(lr.trace(c) for c in cases), capture_output=True, text=True)
    if out.returncode != 0:
        print("driver failed", out.returncode, out.stderr[-2000:])
        return 1
    results = lr.parse_driver(out.stdout)
    if len(results) != len(cases):
        print(f"driver returned {len(results)} of {len(cases)} cases")
        return 1
    totals = {p: {"cases": 0, "skipped": 0, "windows": 0, "unflagged_equal": 0, "flagged": 0, "flagged_differs": 0,
                  "lost": [0, 0, 0, 0]} for p in PROFILES}
    failures = 0
    for i, (case, (c_recs, stats)) in enumerate(zip(cases, results)):
        t = totals[case["profile"]]
        if stats["pending_overflow"]:
            t["skipped"] += 1      # more than 32 open windows: the model has no pending capacity
            continue
        t["cases"] += 1
        problems, st = lr.compare(c_recs, lr.run_model(case))
        for k in ("windows", "unflagged_equal", "flagged", "flagged_differs"):
            t[k] += st[k]
        t["lost"] = [a + b for a, b in zip(t["lost"], stats["lost"])]
        if problems:
            failures += 1
            if failures <= 5:
                print(f"FAIL case {i} ({case['profile']}): " + "; ".join(problems[:3]))
                with open(os.path.join(os.environ.get("TMPDIR", "/tmp"), f"lifecycle_case_{i}.trace"), "w") as fh:
                    fh.write(lr.trace(case))
    for p, t in totals.items():
        print(f"{p:9s} cases {t['cases']:4d} (skipped {t['skipped']}), windows {t['windows']:6d}: "
              f"{t['unflagged_equal']} unflagged = ideal, {t['flagged']} flagged ({t['flagged_differs']} differ from ideal); "
              f"lost RET/EVI/OVF/CON {t['lost']}")
    exercised = all(totals[p]["cases"] > 0 and totals[p]["windows"] > 0 for p in PROFILES)
    flagged = sum(t["flagged"] for t in totals.values())
    differs = sum(t["flagged_differs"] for t in totals.values())
    print(f"lifecycle reference: {N} cases, {failures} failing; flagged windows {flagged}, of which {differs} differ from the ideal")
    if not exercised or flagged == 0 or differs == 0:
        print("FAIL property not exercised")
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
