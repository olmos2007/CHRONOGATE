#!/usr/bin/env python3
"""V3.3 stage C, S32-01: the retention envelope, written down before the run and checked end to end.

    test_resource_envelope.py SIM RUNCHECK WORK

Acceptance case of the roadmap (section 6, r2): IMU 200 Hz, retention 2 s, 256 buffer slots, GPS
(the reference) silent for 2 s. need = ceil(200 x (2 s + 5 ms)) + 2 = 403 > 256: the contract is
incompatible before burst or open windows are counted. Expected, fixed in advance:
  strict_backpressure  refused before the start (exit 1, RETENTION_ENVELOPE, no run directory);
  backpressure         warning before the start, the run completes, the losses are in the ledger
                       (reason EVICTED, samples_evicted == samples_lost_EVICTED), summary EXCEEDED;
  drop_oldest          the same with reason OVERFLOW.
Paired compatible case: IMU 100 Hz (need 203 <= 256), same blackout: every policy, strict included,
completes with capacity_envelope VERIFIED, no pressure loss (EVICTED = OVERFLOW = 0) and every window
evidence COMPLETE. A declared envelope that the real traffic exceeds (strict, 40 Hz declared, 1 kHz
sent) still ends in the controlled strict stop: the envelope is a design check, not a rate guarantee.
"""
import json
import os
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:3000])


def config(policy, imu_rate):
    with open(os.path.join(ROOT, "config", "normal.conf"), encoding="utf-8") as fh:
        text = fh.read()
    text = text.replace("overflow_policy = backpressure", f"overflow_policy = {policy}", 1)
    imu = text.index("[source 1]")
    end = text.index("[source 2]")
    block = text[imu:end].replace("rate_hz = 100", f"rate_hz = {imu_rate}").replace("retention = 1s", "retention = 2s")
    text = text[:imu] + block + text[end:]
    # GPS (10 Hz) silent for 2 s: 20 frames from frame 30 (t = 3 s)
    return text + "\n[fault 1]\ntype = drop\nsource = 3\nat = 30\ncount = 20\n"


def run(name, policy, imu_rate):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(WORK, exist_ok=True)
    conf = os.path.join(WORK, name + ".conf")
    with open(conf, "w", encoding="utf-8") as fh:
        fh.write(config(policy, imu_rate))
    p = subprocess.run([SIM, "-c", conf, "-o", d, "-r", name], capture_output=True, text=True, cwd=ROOT, timeout=120)
    return p, d


def summaries(d):
    with open(os.path.join(d, "server_summary.json"), encoding="utf-8") as fh:
        s = json.load(fh)
    with open(os.path.join(d, "client_summary.json"), encoding="utf-8") as fh:
        c = json.load(fh)
    return s, c


def sealed(d):
    r = subprocess.run([CHECK, d, "--host"], capture_output=True, text=True, cwd=ROOT)
    return r.returncode == 0, r.stdout + r.stderr


# ---- incompatible: 200 Hz x 2 s
p, d = run("exceeded_strict", "strict_backpressure", 200)
expect(p.returncode == 1 and "RETENTION_ENVELOPE" in p.stderr and "403 of 256" in p.stderr
       and not os.path.exists(os.path.join(d, "server_summary.json")),
       "200 Hz x 2 s, strict: refused before the start (RETENTION_ENVELOPE, 403 of 256)", p.stderr)

for policy, reason in (("backpressure", "EVICTED"), ("drop_oldest", "OVERFLOW")):
    p, d = run("exceeded_" + policy, policy, 200)
    expect(p.returncode == 0 and "warning: RETENTION_ENVELOPE [source 1]" in p.stderr,
           f"200 Hz x 2 s, {policy}: warning before the start, run completes", p.stderr)
    if p.returncode != 0:
        continue
    s, c = summaries(d)
    ok, out = sealed(d)
    expect(ok, f"200 Hz x 2 s, {policy}: sealed COMPLETE by cg_runcheck", out)
    lost = {k: s[f"samples_lost_{k}"] for k in ("RETENTION", "EVICTED", "OVERFLOW", "CONTRACT")}
    expect(s["capacity_envelope"] == "EXCEEDED" and s["status"] == "COMPLETE" and c["status"] == "COMPLETE",
           f"200 Hz x 2 s, {policy}: summary capacity_envelope EXCEEDED, both summaries COMPLETE",
           (s["capacity_envelope"], s["status"], c["status"]))
    expect(lost[reason] > 0 and s["samples_evicted"] == lost["EVICTED"],
           f"200 Hz x 2 s, {policy}: losses recorded with reason {reason} ({lost}), none hidden "
           f"(samples_evicted {s['samples_evicted']} == samples_lost_EVICTED)", lost)

# ---- compatible: 100 Hz x 2 s, need 203
for policy in ("strict_backpressure", "backpressure", "drop_oldest"):
    p, d = run("verified_" + policy, policy, 100)
    expect(p.returncode == 0 and "RETENTION_ENVELOPE" not in p.stderr,
           f"100 Hz x 2 s, {policy}: runs without envelope warning", p.stderr)
    if p.returncode != 0:
        continue
    s, c = summaries(d)
    ok, out = sealed(d)
    expect(ok and s["capacity_envelope"] == "VERIFIED" and s["status"] == "COMPLETE" and c["status"] == "COMPLETE",
           f"100 Hz x 2 s, {policy}: COMPLETE, envelope VERIFIED, sealed", (s.get("capacity_envelope"), out))
    expect(s["samples_lost_EVICTED"] == 0 and s["samples_lost_OVERFLOW"] == 0 and s["samples_evicted"] == 0
           and c["dropped_batches"] == 0,
           f"100 Hz x 2 s, {policy}: no pressure loss, no dropped batch",
           {k: s[k] for k in ("samples_lost_EVICTED", "samples_lost_OVERFLOW", "samples_evicted")})
    expect(s["windows_evidence_PARTIAL"] == 0 and s["windows_evidence_COMPLETE"] == s["windows_closed"],
           f"100 Hz x 2 s, {policy}: every window evidence COMPLETE ({s['windows_closed']} windows)",
           {k: s[k] for k in s if k.startswith("windows_evidence_")})

print(f"resource envelope: {failures} failed")
sys.exit(1 if failures else 0)
