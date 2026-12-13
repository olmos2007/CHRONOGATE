#!/usr/bin/env python3
"""Corpus v1: recording -> transform -> expected result.

    test_corpus.py SIM WORK

Checks: the manifest's checksums hold; all five trials and the base are AS EXPECTED (both validators
accept every trial run); a transform is deterministic and leaves the fault columns empty, so the monitor
cannot read what was injected; the checker reports a wrong expectation as MISMATCH and a changed
recording as a checksum mismatch (it is not a rubber stamp)."""
import csv
import json
import os
import shutil
import subprocess
import sys

SIM, WORK = sys.argv[1:3]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORPUS = os.path.join(ROOT, "corpus", "v1")
TOOL = [sys.executable, os.path.join(ROOT, "tools", "corpus.py")]
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        print("     " + str(detail)[:3000])


def run(*args):
    return subprocess.run(TOOL + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)

r = run("verify", CORPUS)
expect(r.returncode == 0 and "checksums OK" in r.stdout, "manifest checksums hold", r.stdout + r.stderr)

r = run("check", CORPUS, "--sim", SIM, "--json")
expect(r.returncode == 0, "every trial AS EXPECTED", r.stdout + r.stderr)
try:
    res = json.loads(r.stdout)
except ValueError:
    res = {"results": [], "synthetic": None}
names = [x["trial"] for x in res["results"]]
expect(names == ["clock_shift", "transport_delay", "lost_candidate", "restart", "weak_observability"],
       "the five trials ran", names)
expect(res["synthetic"] is True, "the corpus says it is synthetic", res.get("synthetic"))
by = {x["trial"]: x for x in res["results"]}
if "clock_shift" in by:
    expect(by["clock_shift"]["verdicts"]["affected"] == {"FAIL": 20}, "clock shift: 20 FAIL",
           by["clock_shift"]["verdicts"])
if "weak_observability" in by:
    expect(by["weak_observability"]["verdicts"]["affected"] == {"INDETERMINATE": 10},
           "weak observability: 10 abstentions", by["weak_observability"]["verdicts"])
if "restart" in by:
    expect(by["restart"]["events"] == {"SOURCE_RESTART": 1, "STALE_EPOCH": 1},
           "restart: one restart, one old-generation frame refused", by["restart"]["events"])

# determinism and a blind input
a, b = os.path.join(WORK, "a"), os.path.join(WORK, "b")
run("apply", CORPUS, "restart", a)
run("apply", CORPUS, "restart", b)
same = open(os.path.join(a, "recording.csv"), "rb").read() == open(os.path.join(b, "recording.csv"), "rb").read()
expect(same, "a transform is deterministic")
with open(os.path.join(a, "recording.csv"), newline="") as f:
    rows = list(csv.DictReader(f))
expect(all(x["fault"] == "" and x["fault_id"] == "0" for x in rows),
       "the transformed recording carries no fault marks")
inj = json.load(open(os.path.join(a, "injections.json")))
expect(len(inj["changes"]) == 101 and inj["recording_sha256"], "the injection log lists every change",
       len(inj["changes"]))

# a wrong expectation is reported
bad = os.path.join(WORK, "bad")
shutil.copytree(CORPUS, bad)
m = json.load(open(os.path.join(bad, "manifest.json")))
for t in m["trials"]:
    if t["name"] == "clock_shift":
        t["expected"]["affected"] = {"verdict": "PASS"}
json.dump(m, open(os.path.join(bad, "manifest.json"), "w"), indent=1)
r = run("check", bad, "--sim", SIM, "--trial", "clock_shift")
expect(r.returncode == 1 and "MISMATCH" in r.stdout, "a wrong expectation is a MISMATCH", r.stdout + r.stderr)

# a changed recording is refused before anything runs
with open(os.path.join(bad, "base", "recording.csv"), "a") as f:
    f.write("99999999999,1,1,1,0,0,,0\n")
r = run("check", bad, "--sim", SIM)
expect(r.returncode == 1 and "SHA-256" in r.stderr, "a changed recording fails the checksum", r.stdout + r.stderr)

print("corpus: %s" % ("OK" if failures == 0 else "%d FAILED" % failures))
sys.exit(1 if failures else 0)
