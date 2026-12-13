#!/usr/bin/env python3
"""The three demonstration episodes end to end through scripts/reproduce.sh, plus the report tools.

    test_episodes.py BUILD_DIR WORK

Checks: every episode is AS EXPECTED (config/episodes/expected.json); the receipt verifies against the
run; the HTML report is self-contained (no external URL is loaded) and shows the receipt digest and
cards; JUnit counts equal the verdicts (FAIL -> failure, INDETERMINATE -> skipped); a FAIL card proves
L > max_skew from the listed samples; a run that was edited after sealing gets no report; a published
receipt that differs from the run is refused."""
import json
import os
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

BUILD, WORK = sys.argv[1:3]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PY = sys.executable
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:3000])


shutil.rmtree(WORK, ignore_errors=True)
env = dict(os.environ, BUILD=BUILD, PYTHON=PY)
r = subprocess.run(["sh", os.path.join(ROOT, "scripts", "reproduce.sh"), "all", WORK], capture_output=True, text=True,
                   env=env, cwd=ROOT, timeout=600)
expect(r.returncode == 0, "reproduce.sh all: exit 0", r.stdout + r.stderr)
expect(r.stderr.count("AS EXPECTED") == 3, "all three episodes AS EXPECTED", r.stderr)
paths = [ln for ln in r.stdout.splitlines() if ln.endswith("report.html")]
expect(len(paths) == 3 and all(os.path.isfile(p) for p in paths), "one report path printed per episode", r.stdout)

for ep, fails, skips in (("normal", 0, 0), ("clock_offset", 20, 0), ("lost_candidate", 0, 17)):
    d = os.path.join(WORK, ep)
    v = subprocess.run([PY, os.path.join(ROOT, "tools", "run_receipt.py"), os.path.join(d, "run"), "--mode", "host",
                        "--verify", os.path.join(d, "receipt.json")], capture_output=True, text=True)
    expect(v.returncode == 0, f"{ep}: published receipt verifies against the run", v.stdout + v.stderr)
    page = open(os.path.join(d, "report.html"), encoding="utf-8").read()
    receipt = json.load(open(os.path.join(d, "receipt.json")))
    expect(receipt["sha256"] in page and json.load(open(os.path.join(d, "provenance.json")))["git_revision"] in page,
           f"{ep}: report shows the receipt digest and the git revision")
    external = re.findall(r'(?:src|href)\s*=\s*["\']?(?:https?:)?//', page)
    expect(not external, f"{ep}: report loads nothing external", external)
    suite = ET.parse(os.path.join(d, "junit.xml")).getroot()
    expect((int(suite.get("failures")), int(suite.get("skipped"))) == (fails, skips),
           f"{ep}: JUnit failures {suite.get('failures')}, skipped {suite.get('skipped')} (expected {fails}, {skips})")

# a FAIL card: L recomputed from the samples shown on it
c = subprocess.run([PY, os.path.join(ROOT, "tools", "window_card.py"), os.path.join(WORK, "clock_offset", "run"),
                    "--mode", "host", "--window", "1:21", "--json", os.path.join(WORK, "card.json")],
                   capture_output=True, text=True)
card = json.load(open(os.path.join(WORK, "card.json")))["cards"][0]
lows = [s["interval_ns"][0] for s in card["samples"]]
highs = [s["interval_ns"][1] for s in card["samples"]]
expect(c.returncode == 0 and card["verdict"] == "FAIL" and max(lows) - min(highs) == card["lower_ns"] > card["max_skew_ns"],
       f"window 1:21 card: L = max(l) - min(h) = {card['lower_ns']} > max_skew {card['max_skew_ns']} from its own samples",
       c.stdout + c.stderr)
lost = subprocess.run([PY, os.path.join(ROOT, "tools", "window_card.py"), os.path.join(WORK, "lost_candidate", "run"),
                       "--mode", "host", "--window", "1:31"], capture_output=True, text=True)
expect("flag LOSS" in lost.stdout and "INDETERMINATE" in lost.stdout, "lost candidate card names the LOSS flag", lost.stdout)

# an edited run gets no report; a different published receipt is refused
bad = os.path.join(WORK, "edited")
shutil.copytree(os.path.join(WORK, "normal", "run"), bad)
with open(os.path.join(bad, "windows.csv"), "a") as f:
    f.write("")
lines = open(os.path.join(bad, "events.csv")).read().split("\n")
lines[1] = lines[1].replace(",ACCEPT,", ",DUPLICATE,", 1)
open(os.path.join(bad, "events.csv"), "w").write("\n".join(lines))
e = subprocess.run([PY, os.path.join(ROOT, "tools", "run_report.py"), bad, "--mode", "host", "-o",
                    os.path.join(WORK, "edited.html")], capture_output=True, text=True)
expect(e.returncode == 2 and "REJECTED" in e.stderr and not os.path.exists(os.path.join(WORK, "edited.html")),
       "a run edited after sealing gets no report", e.stderr)
other = subprocess.run([PY, os.path.join(ROOT, "tools", "run_report.py"), os.path.join(WORK, "normal", "run"), "--mode", "host",
                        "-o", os.path.join(WORK, "x.html"), "--receipt", os.path.join(WORK, "clock_offset", "receipt.json")],
                       capture_output=True, text=True)
expect(other.returncode == 2 and "differs" in other.stderr, "a receipt of another run is refused", other.stderr)
sys.exit(1 if failures else 0)
