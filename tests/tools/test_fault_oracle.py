#!/usr/bin/env python3
"""The fault oracle (tests/qnx/fault_oracle.py) must reject every way a faulted campaign can look clean."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ORACLE = os.path.join(ROOT, "tests", "qnx", "fault_oracle.py")
HEADER = "case,repeat,run_id,inject,inject_at_s,run_qnx_exit,supervisor,elapsed_s,leftovers\n"
GOOD = {
    "none_1": ("none", "none", "finished", "none", "COMPLETE", ("0", "0", "0"), True),
    "replay_kill_1": ("replay_kill", "KILL:cg_replay:1", "finished", "none", "INCOMPLETE", ("137", "0", "1"), True),
    "monitor_stop_1": ("monitor_stop", "STOP:cg_monitor:2", "finished", "none", "TIMEOUT", ("none", "none", "1"), True),
}


def campaign(tmp, runs):
    lines = [HEADER]
    for rid, (case, inject, sup, left, status, exits, manifest) in runs.items():
        lines.append(f"{case},1,{rid},{inject},4,1,{sup},10,{left}\n")
        d = os.path.join(tmp, rid)
        os.makedirs(d)
        with open(os.path.join(d, "run_status.txt"), "w") as f:
            f.write(f"status={status}\nreplay_exit={exits[0]}\nmonitor_exit={exits[1]}\nruncheck_exit={exits[2]}\n")
        if manifest:
            open(os.path.join(d, "manifest.json"), "w").write("{}")
    with open(os.path.join(tmp, "campaign.csv"), "w") as f:
        f.writelines(lines)


def run(runs):
    with tempfile.TemporaryDirectory() as tmp:
        campaign(tmp, runs)
        p = subprocess.run([sys.executable, ORACLE, tmp], capture_output=True, text=True)
        return p.returncode, p.stdout


def variant(rid, **change):
    runs = dict(GOOD)
    case, inject, sup, left, status, exits, manifest = runs[rid]
    vals = dict(case=case, inject=inject, sup=sup, left=left, status=status, exits=exits, manifest=manifest)
    vals.update(change)
    runs[rid] = (vals["case"], vals["inject"], vals["sup"], vals["left"], vals["status"], vals["exits"], vals["manifest"])
    return runs


def main():
    rc, out = run(GOOD)
    assert rc == 0 and "fault oracle: PASS" in out, out
    bad = {
        "faulted run reported COMPLETE": variant("replay_kill_1", status="COMPLETE", exits=("0", "0", "0")),
        "control run not COMPLETE": variant("none_1", status="INCOMPLETE"),
        "process left alive": variant("monitor_stop_1", left="cg_replay:7 "),
        "supervisor killed by the watchdog": variant("monitor_stop_1", sup="hung"),
        "COMPLETE with a non-zero exit": variant("none_1", exits=("0", "1", "0")),
        "COMPLETE without manifest": variant("none_1", manifest=False),
        "fault not injected": variant("replay_kill_1", inject="INVALID_TEST"),
    }
    for name, runs in bad.items():
        rc, out = run(runs)
        assert rc != 0 and "fault oracle: FAIL" in out, f"{name}: accepted\n{out}"
        print(f"rejected: {name}")
    # T28: a PASS window closed after the producer's disconnect must be rejected
    with tempfile.TemporaryDirectory() as tmp:
        campaign(tmp, GOOD)
        d = os.path.join(tmp, "replay_kill_1")
        hdr = "run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,capture_raw,capture_ns,arrival_ns\n"
        open(os.path.join(d, "events.csv"), "w").write(hdr + "r,1,0,CLIENT_DISCONNECTED,0,0,0,0,0,0,,1000\n")
        whdr = "window_id,closed_arrival_ns,verdict\n"
        open(os.path.join(d, "windows.csv"), "w").write(whdr + "1,900,PASS\n2,1100,INDETERMINATE\n")
        p = subprocess.run([sys.executable, ORACLE, tmp], capture_output=True, text=True)
        assert p.returncode == 0, p.stdout
        open(os.path.join(d, "windows.csv"), "a").write("3,1200,PASS\n")
        p = subprocess.run([sys.executable, ORACLE, tmp], capture_output=True, text=True)
        assert p.returncode != 0 and "after the disconnect" in p.stdout, p.stdout
        open(os.path.join(d, "events.csv"), "w").write(hdr)
        p = subprocess.run([sys.executable, ORACLE, tmp], capture_output=True, text=True)
        assert p.returncode != 0 and "no CLIENT_DISCONNECTED" in p.stdout, p.stdout
    print("rejected: PASS after a producer disconnect; a missing CLIENT_DISCONNECTED")
    print("fault oracle checks passed")


if __name__ == "__main__":
    main()
