#!/usr/bin/env python3
"""V3.3 stage D1, S-08: the final receipt of a sealed run.

    test_run_receipt.py SIM RUNCHECK WORK

Fixed in advance: a receipt is published once, outside the run directory, and never replaced;
it re-verifies against the unchanged run; it binds the exact manifest bytes and the supervisor
record (digest and exit codes); any later change of the run, the supervisor record or the
receipt is detected; a receipt inside the run directory or through a symbolic link is refused;
a diagnostic (allow_incomplete) report never carries a VERIFIED receipt.
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "tools", "run_receipt.py")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import analyze_run as ar  # noqa: E402

failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip()[:2000])


def receipt(run, *args):
    p = subprocess.run([sys.executable, TOOL, run, "--mode", "host", *args], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def status_file(run, **over):
    fields = {"run_id": "rcpt", "status": "COMPLETE", "end_phase": "FINALIZE", "replay_exit": "0",
              "monitor_exit": "0", "runcheck_exit": "0", "signals": "0"}
    fields.update(over)
    with open(os.path.join(run, "run_status.txt"), "w", encoding="utf-8") as fh:
        fh.write("".join(f"{k}={v}\n" for k, v in fields.items()))


shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
run = os.path.join(WORK, "run")
p = subprocess.run([SIM, "-c", os.path.join(ROOT, "config", "normal.conf"), "-o", run, "-r", "rcpt"],
                   capture_output=True, text=True)
expect(p.returncode == 0, "host run completes", p.stderr)
p = subprocess.run([CHECK, run, "--host"], capture_output=True, text=True)
expect(p.returncode == 0, "run sealed", p.stderr)

r1 = os.path.join(WORK, "r1.json")
rc, out = receipt(run, "--write", r1)
expect(rc == 0 and "COMPLETE_UNSUPERVISED" in out, "receipt written for an unsupervised host run", out)
doc = json.load(open(r1))
with open(os.path.join(run, "manifest.json"), "rb") as fh:
    expect(doc["manifest_sha256"] == hashlib.sha256(fh.read()).hexdigest(), "receipt binds the exact manifest bytes")
seal = doc.pop("sha256")
expect(seal == hashlib.sha256(ar.canonical_json(doc)).hexdigest(), "receipt digest covers every other field")
expect(doc["execution"] == "NOT_RECORDED" and doc["supervisor_sha256"] is None, "no supervisor record, none claimed")
expect(doc["server_schema"].endswith("/3") and doc["client_outcome"] == "COMPLETE", "schemas and client outcome bound")
rc, out = receipt(run, "--verify", r1)
expect(rc == 0, "receipt verifies against the unchanged run", out)
rc, out = receipt(run, "--write", r1)
expect(rc == 2 and "never replaced" in out, "an existing receipt is never replaced", out)
rc, out = receipt(run, "--write", os.path.join(run, "receipt.json"))
expect(rc == 2 and "outside the run directory" in out and not os.path.exists(os.path.join(run, "receipt.json")),
       "a receipt inside the run directory is refused (no manifest/receipt cycle)", out)
link = os.path.join(WORK, "link.json")
os.symlink(r1, link)
rc, out = receipt(run, "--verify", link)
expect(rc == 2 and "symbolic link" in out, "a receipt through a symbolic link is refused", out)

# The supervisor record is written after sealing: the receipt is what binds it.
status_file(run)
rc, out = receipt(run, "--verify", r1)
expect(rc == 2 and "execution" in out and "supervisor_sha256" in out, "a supervisor record added later is detected", out)
r2 = os.path.join(WORK, "r2.json")
rc, out = receipt(run, "--write", r2)
expect(rc == 0 and " COMPLETE " in out, "supervised COMPLETE receipt", out)
doc2 = json.load(open(r2))
expect(doc2["supervisor_fields"]["runcheck_exit"] == "0" and doc2["terminal_status"] == "COMPLETE",
       "exit codes and terminal status bound")
status_file(run, signals="0", note="edited")
rc, out = receipt(run, "--verify", r2)
expect(rc == 2 and "supervisor_sha256" in out, "an edited supervisor record is detected", out)
status_file(run, status="TIMEOUT", end_phase="RUN")
rc, out = receipt(run, "--verify", r2)
expect(rc == 2, "a supervisor record changed to TIMEOUT is detected", out)
status_file(run, monitor_exit="1")
rc, out = receipt(run, "--write", os.path.join(WORK, "r3.json"))
expect(rc == 2 and "contradicts" in out, "COMPLETE with a non-zero exit code is refused", out)
status_file(run)

# A diagnostic report (allow_incomplete) never carries a VERIFIED receipt, even of an intact run.
rep = ar.load_run(run, "host", allow_incomplete=True)
expect(rep["receipt"]["validation"] == "UNVERIFIED" and rep["receipt"]["terminal_status"] == "UNVERIFIED",
       "a diagnostic receipt is UNVERIFIED", rep["receipt"])

# Tampering with the receipt or with the evidence
bad = json.load(open(r2))
bad["terminal_status"] = "COMPLETE_UNSUPERVISED"
rb = os.path.join(WORK, "bad.json")
json.dump(bad, open(rb, "w"))
rc, out = receipt(run, "--verify", rb)
expect(rc == 2 and "terminal_status" in out, "an edited receipt is detected", out)
with open(os.path.join(run, "windows.csv"), "ab") as fh:
    fh.write(b"\n")
rc, out = receipt(run, "--verify", r2)
expect(rc == 2 and "windows.csv" in out, "a changed artefact is refused before any comparison", out)


print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
