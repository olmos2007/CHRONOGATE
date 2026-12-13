#!/usr/bin/env python3
"""run_diff: windows matched by their reference event, causes told apart.

    test_run_diff.py SIM SIM_TIE_LATER RUNCHECK WORK

Scenario: normal.conf with GPS frames 30 and 60 stamped 5 ms late, so each of those references lies
exactly between two IMU samples (a tie at the tolerance). The regular monitor takes the earlier sample;
a test build (CG_TEST_TIE_LATER) takes the later one. Expected: an IMPLEMENTATION difference in
exactly those two windows (selection, skew 5 -> 8 ms), every verdict PASS in both, totals equal.
Also: a run against itself shows no difference; normal vs clock_offset is CONFIGURATION; the same
configuration with another scenario seed is INPUT; one window more at the start does not shift
the matching (keys are reference events, not window ids)."""
import json
import os
import shutil
import subprocess
import sys

SIM, SIM_TIE, CHECK, WORK = sys.argv[1:5]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DIFF = [sys.executable, os.path.join(ROOT, "tools", "run_diff.py")]
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        print("     " + str(detail)[:3000])


def make(name, text, sim=SIM):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    open(d + ".conf", "w").write(text)
    assert subprocess.run([sim, "-c", d + ".conf", "-o", d, "-r", "diff"], capture_output=True).returncode == 0
    assert subprocess.run([CHECK, d, "--host"], capture_output=True).returncode == 0
    return d


def diff(a, b):
    j = os.path.join(WORK, "d.json")
    p = subprocess.run(DIFF + [a, b, "--mode", "host", "--json", j], capture_output=True, text=True)
    return p.returncode, json.load(open(j)), p.stdout


os.makedirs(WORK, exist_ok=True)
normal = open(os.path.join(ROOT, "config", "normal.conf")).read()
tie = normal + "\n[fault 1]\ntype = skew\nsource = 3\nat = 30\nvalue = 5ms\n\n[fault 2]\ntype = skew\nsource = 3\nat = 60\nvalue = 5ms\n"
a, b = make("tie_a", tie), make("tie_b", tie, SIM_TIE)
rc, d, out = diff(a, b)
refs = sorted(c["window"] for c in d["differences"])
expect(rc == 1 and d["cause"] == "IMPLEMENTATION" and d["totals_equal"] and d["totals"]["A"] == {"PASS": 100},
       "tie build: IMPLEMENTATION, totals equal (100 PASS in both)", out)
expect(refs == ["group 1 ref GPS#30@1", "group 1 ref GPS#60@1"], f"exactly the two tie windows differ: {refs}", out)
expect(all(set(c["changes"]) == {"selection", "skew_ns", "lower_ns", "upper_ns"} for c in d["differences"])
       and all(c["changes"]["skew_ns"] == [5000000, 8000000] for c in d["differences"]),
       "they differ in the selection and skew 5 -> 8 ms, not in the verdict", out)
rc, d, out = diff(a, a)
expect(rc == 0 and d["cause"] == "NONE", "a run against itself: no difference", out)
rc, d, out = diff(make("n", normal), make("co", open(os.path.join(ROOT, "config", "episodes", "clock_offset.conf")).read()))
expect(rc == 1 and d["cause"] == "CONFIGURATION" and len(d["differences"]) == 20, "normal vs clock_offset: CONFIGURATION, 20 windows", out)
# same configuration, different scenario: replay n's scenario without the first GPS frame
import csv
src = os.path.join(WORK, "n", "scenario.csv")
rows = list(csv.reader(open(src)))
first_gps = next(i for i, r in enumerate(rows) if i and r[1] == "3")
del rows[first_gps]
scn = os.path.join(WORK, "scn_minus_first_gps.csv")
csv.writer(open(scn, "w", newline="")).writerows(rows)
d2 = os.path.join(WORK, "input")
shutil.rmtree(d2, ignore_errors=True)
assert subprocess.run([SIM, "-c", os.path.join(WORK, "n.conf"), "-s", scn, "-o", d2, "-r", "diff"], capture_output=True).returncode == 0
assert subprocess.run([CHECK, d2, "--host"], capture_output=True).returncode == 0
rc, d, out = diff(os.path.join(WORK, "n"), d2)
only = [c for c in d["differences"] if "only_in" in c]
expect(d["cause"] == "INPUT" and len(d["differences"]) == 1 and only and only[0]["only_in"] == "A",
       "same configuration, first GPS frame removed: INPUT; only that window differs (later windows, renumbered, still match)", out)
sys.exit(1 if failures else 0)
