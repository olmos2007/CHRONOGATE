#!/usr/bin/env python3
"""V3.3 stage D3: the streaming verifier equals the exact reader, with bounded memory.

    test_stream_verify.py SIM RUNCHECK WORK

Fixed in advance:
  1. on every run the monitor writes (demo, normal, drop_oldest overflow with losses, dense 40 s,
     the sealed V3.2 legacy fixture) the streaming receipt is byte-identical to the exact reader's,
     and every count in the streaming summary equals the exact reader's (events by type, windows by
     status / evidence / verdict, batches, BUSY rows, percentiles);
  2. a monitor-written run needs a look-ahead of at most 2 rows: --quota 2 still verifies;
  3. a 600 s run (300,000 rows) is refused by the exact reader's budget as RESOURCE_LIMIT, verified
     by the streaming one; with the exact budget lifted both give the same receipt, and the
     streaming verifier's peak memory is lower;
  4. limits are RESOURCE_LIMIT, never a verdict: a reordered windows.csv (the exact reader accepts
     it, the order is not part of the contract) and a byte quota smaller than the run;
  5. a tampered long run (one byte) is REJECTED.
(The 47 mutations of test_validator_parity also run through the streaming verifier.)
"""
import hashlib
import json
import os
import resource
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
import analyze_run as ar  # noqa: E402
from collections import Counter  # noqa: E402

failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail)[:3000])


def stream(run, *extra):
    j = run.rstrip("/") + ".stream.json"
    if os.path.exists(j):
        os.remove(j)
    p = subprocess.run([sys.executable, os.path.join(TOOLS, "stream_verify.py"), run, "--mode", "host", "--json", j, *extra],
                       capture_output=True, text=True)
    return p.returncode, json.load(open(j)) if os.path.exists(j) else {"verdict": "?", "out": p.stdout + p.stderr}


def make(name, text):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    cfg = os.path.join(WORK, name + ".conf")
    with open(cfg, "w") as fh:
        fh.write(text)
    p = subprocess.run([SIM, "-c", cfg, "-o", d, "-r", name], capture_output=True, text=True)
    q = subprocess.run([CHECK, d, "--host"], capture_output=True, text=True)
    expect(p.returncode == 0 and q.returncode == 0, f"{name}: run written and sealed", p.stderr + q.stderr)
    return d


def exact_summary(run):
    m = ar.metrics("host", run["server"], run["events"], run["windows"], run["batches"], None, run["config"][0])
    ok = [b["core_ns"] for b in run["batches"] if b["status"] == 0]
    return {"events": len(run["events"]), "events_by_type": dict(sorted(Counter(e["event_type"] for e in run["events"]).items())),
            "windows": len(run["windows"]), "windows_by_status": m["windows"]["by_status"],
            "windows_by_evidence": dict(sorted(Counter(w["evidence"] for w in run["windows"] if not run["legacy_schema"]).items())),
            "windows_by_verdict": dict(sorted(Counter(w["verdict"] for w in run["windows"] if not run["legacy_schema"]).items())),
            "batches": len(run["batches"]), "busy_replies_seen_by_monitor": m["busy_replies"],
            "scenario_rows": len(run["scenario"]), "close_latency_ns": m["windows"]["close_latency_ns"],
            "core_ns_ok_batches": ar.pct(ok)}


os.makedirs(WORK, exist_ok=True)
normal = open(os.path.join(ROOT, "config", "normal.conf")).read()
runs = {
    "demo": make("demo", open(os.path.join(ROOT, "config", "demo.conf")).read()),
    "normal": make("normal", normal),
    "overflow": make("overflow", normal.replace("= backpressure", "= drop_oldest").replace("rate_hz = 100", "rate_hz = 2000")
                     .replace("latency = 40ms", "latency = 250ms").replace("1@5ms", "1@1ms")),
    "dense": make("dense", normal.replace("rate_hz = 10\n", "rate_hz = 200\n").replace("duration = 10s", "duration = 40s")),
}
legacy = os.path.join(WORK, "legacy")
shutil.rmtree(legacy, ignore_errors=True)
shutil.copytree(os.path.join(ROOT, "tests", "fixtures", "legacy_v32_host"), legacy)
runs["legacy_v32"] = legacy

# 1 + 2: equality and look-ahead
for name, d in runs.items():
    exact = ar.load_run(d, "host")
    rc, out = stream(d)
    expect(rc == 0 and out["verdict"] == "VERIFIED", f"{name}: streaming VERIFIED", out)
    if rc != 0:
        continue
    expect(out["receipt"] == exact["receipt"], f"{name}: receipt identical to the exact reader's ({exact['receipt']['sha256'][:12]})",
           (out["receipt"], exact["receipt"]))
    ex = exact_summary(exact)
    diff = {k: (out["summary"][k], ex[k]) for k in ex if out["summary"].get(k) != ex[k]}
    expect(not diff, f"{name}: every streaming count and percentile equals the exact one", diff)
    rc, out = stream(d, "--quota", "2")
    expect(rc == 0, f"{name}: verifies with a look-ahead quota of 2 rows", out)
lost = json.load(open(os.path.join(runs["overflow"], "server_summary.json")))
expect(lost["samples_lost_OVERFLOW"] > 0, f"overflow run records losses ({lost['samples_lost_OVERFLOW']} OVERFLOW)")

# 3: long run beyond the exact reader's budget
long = make("long", normal.replace("duration = 10s", "duration = 600s"))
p = subprocess.run([sys.executable, os.path.join(TOOLS, "analyze_run.py"), long, "--mode", "host"], capture_output=True, text=True)
expect(p.returncode == 2 and "RESOURCE_LIMIT" in p.stderr and "budget" in p.stderr,
       "600 s run: exact reader stops at its budget with RESOURCE_LIMIT", p.stderr)
rc, out = stream(long, "--quota", "64")
expect(rc == 0 and out["summary"]["events"] > 100000, f"600 s run: streaming VERIFIED ({out.get('summary', {}).get('events')} events, quota 64)", out)
# peak resident set of this process image (VmHWM; ru_maxrss would include the forking parent's)
HWM = "print(next(int(l.split()[1]) for l in open('/proc/self/status') if l.startswith('VmHWM')))"
probe = ("import sys, json, resource; sys.path.insert(0, %r); import analyze_run as ar; "
         "ar.MAX_TOTAL_ROWS = 10**9; ar.MAX_TOTAL_BYTES = 1 << 34; "
         "r = ar.load_run(%r, 'host'); print(json.dumps(r['receipt'])); " +
         HWM) % (TOOLS, long)
p = subprocess.run([sys.executable, "-c", probe], capture_output=True, text=True)
exact_receipt, exact_kib = json.loads(p.stdout.splitlines()[0]), int(p.stdout.splitlines()[1])
probe_s = ("import sys, resource; sys.path.insert(0, %r); import stream_verify as sv; "
           "sv.verify(%r, 'host', 64); " + HWM) % (TOOLS, long)
p = subprocess.run([sys.executable, "-c", probe_s], capture_output=True, text=True)
stream_kib = int(p.stdout.strip().splitlines()[-1])
expect(out.get("receipt") == exact_receipt, "600 s run: same receipt as the exact reader with its budget lifted")
expect(stream_kib * 4 < exact_kib, f"600 s run: peak RSS streaming {stream_kib} KiB < exact {exact_kib} KiB")
print(f"     rows: {sum(1 for _ in open(os.path.join(long, 'events.csv')))} events; peak RSS exact {exact_kib} KiB, streaming {stream_kib} KiB")

# 4: limits are not verdicts
re = os.path.join(WORK, "reordered")
shutil.rmtree(re, ignore_errors=True)
shutil.copytree(runs["normal"], re)
os.remove(os.path.join(re, "manifest.json"))
lines = open(os.path.join(re, "windows.csv")).read().split("\n")
lines[1], lines[2] = lines[2], lines[1]
open(os.path.join(re, "windows.csv"), "w").write("\n".join(lines))
m = {"schema": ar.MANIFEST_SCHEMA, "run_id": "normal", "mode": "host", "status": "COMPLETE", "reasons": []}
for name in ar.expected_files("host"):
    blob = open(os.path.join(re, name), "rb").read()
    m[f"file.{name}.bytes"], m[f"file.{name}.sha256"] = len(blob), hashlib.sha256(blob).hexdigest()
    if name in ("events.csv", "windows.csv", "batches.csv"):
        m[f"file.{name}.rows"] = blob.count(b"\n") - 1
json.dump(m, open(os.path.join(re, "manifest.json"), "w"))
ar.load_run(re, "host")
rc, out = stream(re)
expect(rc == 4 and out["verdict"] == "RESOURCE_LIMIT", "reordered windows.csv: exact accepts, streaming says RESOURCE_LIMIT (no claim)", out)
# a repeated outcome event right after the first: both readers reject it
dup = os.path.join(WORK, "dup_outcome")
shutil.rmtree(dup, ignore_errors=True)
shutil.copytree(runs["normal"], dup)
ev = open(os.path.join(dup, "events.csv")).read().split("\n")
i = next(k for k, line in enumerate(ev) if ",ALIGN_OK," in line)
ev.insert(i + 1, ev[i])
open(os.path.join(dup, "events.csv"), "w").write("\n".join(ev))
srv = json.load(open(os.path.join(dup, "server_summary.json")))
srv["log_events_written"] += 1
open(os.path.join(dup, "server_summary.json"), "w").write(json.dumps(srv, indent=2))
os.remove(os.path.join(dup, "manifest.json"))
m["run_id"] = "normal"
for name in ar.expected_files("host"):
    blob = open(os.path.join(dup, name), "rb").read()
    m[f"file.{name}.bytes"], m[f"file.{name}.sha256"] = len(blob), hashlib.sha256(blob).hexdigest()
    if name in ("events.csv", "windows.csv", "batches.csv"):
        m[f"file.{name}.rows"] = blob.count(b"\n") - 1
json.dump(m, open(os.path.join(dup, "manifest.json"), "w"))
try:
    ar.load_run(dup, "host")
    exact_dup = "VERIFIED"
except ar.StrictError as exc:
    exact_dup = "REJECTED: " + str(exc)
rc, out = stream(dup)
expect(exact_dup.startswith("REJECTED") and "several outcome" in exact_dup and rc == 2 and "several outcome" in out.get("reason", ""),
       "repeated outcome event: both readers REJECT", (exact_dup, out))
rc, out = stream(runs["normal"], "--max-bytes", "1000")
expect(rc == 4 and out["verdict"] == "RESOURCE_LIMIT", "byte quota below the run size: RESOURCE_LIMIT", out)

# 5: tampering is still a rejection
bad = os.path.join(WORK, "long_bad")
shutil.rmtree(bad, ignore_errors=True)
shutil.copytree(long, bad)
with open(os.path.join(bad, "events.csv"), "r+b") as fh:
    fh.seek(-3, 2)
    c = fh.read(1)
    fh.seek(-3, 2)
    fh.write(b"9" if c != b"9" else b"8")
rc, out = stream(bad, "--quota", "64")
expect(rc == 2 and out["verdict"] == "REJECTED" and "SHA-256" in out["reason"], "tampered long run: REJECTED", out)

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
