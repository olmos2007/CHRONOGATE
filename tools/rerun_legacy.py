#!/usr/bin/env python3
"""rerun_legacy.py - regenerate a V3.2 (schema /2) HOST run under the current schema (/3).

    python3 tools/rerun_legacy.py OLD_RUN_DIR OUT_DIR [--sim build/cg_host_sim] [--runcheck build/cg_runcheck]
                                  [-p BATCH_PERIOD_MS] [-b MAX_BATCH]

Why: V3.2 recorded no loss ledger, so whether a window's selection was complete cannot be decided
from its artefacts; analyze_run.py reads such runs only with evidence UNKNOWN. Host runs are
deterministic (same config, scenario and virtual time give the same frames and arrivals), so the
honest way to obtain evidence and verdicts is to run them again with the current monitor.

What it does:
  1. reads OLD_RUN_DIR through analyze_run.load_run (sealed manifest, sizes and SHA-256 verified);
     refuses QNX runs (their arrival times came from real IPC and cannot be reproduced) and runs
     that are already /3;
  2. runs cg_host_sim with the stored config.conf and scenario.csv into OUT_DIR, run_id
     <old run_id>_v33, and seals it with cg_runcheck;
  3. checks fidelity: the same frames sent and accepted, and the same sequence of frames per batch
     as the old batches.csv (otherwise the batching options differ: pass -p / -b);
  4. prints how the windows compare (same reference) and the evidence / verdict counts.
It is a NEW run with its own manifest, not a conversion: the old directory is never modified.
Exit codes: 0 regenerated and faithful, 1 failed or not faithful, 2 usage / not applicable.
"""
import argparse
import os
import subprocess
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("old_run")
    ap.add_argument("out_dir")
    ap.add_argument("--sim", default="build/cg_host_sim")
    ap.add_argument("--runcheck", default="build/cg_runcheck")
    ap.add_argument("-p", dest="period_ms")
    ap.add_argument("-b", dest="max_batch")
    a = ap.parse_args()

    try:
        old = ar.load_run(a.old_run, "host")
    except ar.StrictError as exc:
        print(f"rerun_legacy: the old run does not verify: {exc}", file=sys.stderr)
        return 2
    if not old["legacy_schema"]:
        print("rerun_legacy: the run already has schema /3; nothing to regenerate", file=sys.stderr)
        return 2
    if os.path.exists(a.out_dir):
        print(f"rerun_legacy: {a.out_dir} exists; choose a new directory", file=sys.stderr)
        return 2
    os.makedirs(a.out_dir)
    cfg = os.path.join(a.out_dir, "legacy_input.conf")
    scen = os.path.join(a.out_dir, "legacy_input_scenario.csv")
    with open(os.path.join(a.old_run, "config.conf"), "rb") as src, open(cfg, "wb") as dst:
        dst.write(src.read())
    with open(os.path.join(a.old_run, "scenario.csv"), "rb") as src, open(scen, "wb") as dst:
        dst.write(src.read())
    run_dir = os.path.join(a.out_dir, "run")
    run_id = f"{old['server']['run_id']}_v33"
    cmd = [a.sim, "-c", cfg, "-s", scen, "-o", run_dir, "-r", run_id]
    if a.period_ms: cmd += ["-p", a.period_ms]
    if a.max_batch: cmd += ["-b", a.max_batch]
    sim = subprocess.run(cmd, capture_output=True, text=True)
    seal = subprocess.run([a.runcheck, run_dir, "--host"], capture_output=True, text=True)
    if seal.returncode != 0:
        print(f"rerun_legacy: the new run is not COMPLETE (sim exit {sim.returncode}):\n{seal.stdout}{sim.stderr}", file=sys.stderr)
        return 1
    new = ar.load_run(run_dir, "host")

    problems = []
    for key in ("frames_sent", "frames_accepted", "frames_rejected"):
        if old["client"].get(key) != new["client"].get(key):
            problems.append(f"{key}: old {old['client'].get(key)} new {new['client'].get(key)}")
    old_shape = [b["frames"] for b in old["batches"]]
    new_shape = [b["frames"] for b in new["batches"]]
    if old_shape != new_shape:
        problems.append(f"batching differs ({len(old_shape)} vs {len(new_shape)} batches): pass the original -p / -b")

    old_w = {(w["group_id"], w["ref_ns"]): w for w in old["windows"]}
    changed = []
    for w in new["windows"]:
        o = old_w.get((w["group_id"], w["ref_ns"]))
        if o is None or (o["status"], o["matched"], o["skew_ns"]) != (w["status"], w["matched"], w["skew_ns"]):
            changed.append((w["ref_ns"], o and o["status"], w["status"], w["evidence"], w["verdict"]))
    print(f"regenerated {old['server']['run_id']} -> {run_dir} (run_id {run_id}, schema /3, sealed COMPLETE)")
    print(f"  windows: old {len(old['windows'])}, new {len(new['windows'])}; "
          f"measurement changed in {len(changed)} (V3.3 lifecycle and exact bounds)")
    for ref, was, now, ev, vd in changed[:10]:
        print(f"    ref {ref}: {was} -> {now} ({ev}, {vd})")
    print(f"  evidence {dict(sorted(Counter(w['evidence'] for w in new['windows']).items()))}, "
          f"verdict {dict(sorted(Counter(w['verdict'] for w in new['windows']).items()))}")
    if problems:
        print("  NOT FAITHFUL to the old run:")
        for p in problems:
            print(f"    - {p}")
        return 1
    print("  faithful: same frames, same acceptance, same batch boundaries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
