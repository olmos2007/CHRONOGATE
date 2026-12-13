#!/usr/bin/env python3
"""Swiss-clock P0-02: one set of damaged run directories, judged by BOTH validators.

    test_manifest_verify.py SIM RUNCHECK WORK

A run is produced by the host simulator and sealed by `cg_runcheck` (manifest.json). Each case
below copies it and applies one change after sealing. Every case must be rejected by
`cg_runcheck --verify` (C, also usable on the target) and by `analyze_run.py --mode host` (strict),
and the untouched copy must be accepted by both - so the two rule sets cannot drift apart.
On revision 8752375 `--verify` did not exist and analyze_run accepted an edited events.csv.
"""
import json
import os
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ANALYZE = [sys.executable, os.path.join(ROOT, "tools", "analyze_run.py")]
failures = 0


def run(args):
    return subprocess.run(args, capture_output=True, text=True, cwd=ROOT)


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + detail.strip().replace("\n", "\n     "))


def edit_csv_cell(path, column, transform):
    """Changes one cell of the first data row that has a value in `column`, keeping the file size
    when the new value has the same length."""
    with open(path, encoding="utf-8") as fh:
        lines = fh.read().split("\n")
    header = lines[0].split(",")
    col = header.index(column)
    for i in range(1, len(lines)):
        cells = lines[i].split(",")
        if len(cells) == len(header) and cells[col] not in ("", "0"):
            cells[col] = transform(cells[col])
            lines[i] = ",".join(cells)
            break
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines))


def same_length_change(value):
    last = value[-1]
    return value[:-1] + ("1" if last != "1" else "2")


def truncate(path):
    with open(path, "rb") as fh:
        data = fh.read()
    with open(path, "wb") as fh:
        fh.write(data[: len(data) // 2])


def edit_manifest(path, fn):
    with open(path, encoding="utf-8") as fh:
        m = json.load(fh)
    fn(m)
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(m, fh, indent=2)


os.makedirs(WORK, exist_ok=True)
base = os.path.join(WORK, "sealed")
shutil.rmtree(base, ignore_errors=True)
r = run([SIM, "-c", "config/demo.conf", "-o", base, "-r", "sealed"])
expect(r.returncode == 0, "host run completes", r.stderr)
r = run([CHECK, base, "--host"])
expect(r.returncode == 0, "cg_runcheck seals the run", r.stdout)

# cg_runcheck never rewrites an existing manifest (a second call must not launder an edit)
r = run([CHECK, base, "--host"])
expect(r.returncode != 0 and "manifest" in (r.stdout + r.stderr), "cg_runcheck refuses to overwrite manifest.json",
       r.stdout + r.stderr)

CASES = [
    # name, action(run_dir)
    ("T30 untouched run", None),
    ("T31 age_ns edited after sealing (same size)",
     lambda d: edit_csv_cell(os.path.join(d, "events.csv"), "age_ns", same_length_change)),
    ("T31 windows.csv matched count edited (same size)",
     lambda d: edit_csv_cell(os.path.join(d, "windows.csv"), "matched", same_length_change)),
    ("T32 events.csv truncated", lambda d: truncate(os.path.join(d, "events.csv"))),
    ("T32 config.conf edited", lambda d: open(os.path.join(d, "config.conf"), "a").write("# edited\n")),
    ("T33 manifest.json missing", lambda d: os.remove(os.path.join(d, "manifest.json"))),
    ("T33 manifest without a required file entry",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"),
                             lambda m: [m.pop(k) for k in list(m) if k.startswith("file.windows.csv.")])),
    ("T33 manifest with a wrong size",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"),
                             lambda m: m.__setitem__("file.batches.csv.bytes", m["file.batches.csv.bytes"] + 1))),
    ("T33 manifest schema unknown",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"), lambda m: m.__setitem__("schema", "chronogate.run_manifest/99"))),
    ("T33 manifest status INCOMPLETE",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"), lambda m: m.__setitem__("status", "INCOMPLETE"))),
    ("T35 manifest run_id of another run",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"), lambda m: m.__setitem__("run_id", "other"))),
    ("T35 manifest mode qnx for a host run",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"), lambda m: m.__setitem__("mode", "qnx"))),
    ("T33 manifest names an unexpected file",
     lambda d: edit_manifest(os.path.join(d, "manifest.json"), lambda m: m.__setitem__("file.extra.csv.bytes", 1))),
]

for name, action in CASES:
    d = os.path.join(WORK, "case")
    shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(base, d)
    if action is not None:
        action(d)
    rc = run([CHECK, "--verify", d, "--host"])
    ra = run(ANALYZE + [d, "--mode", "host"])
    if action is None:
        expect(rc.returncode == 0, f"{name}: cg_runcheck --verify accepts", rc.stdout + rc.stderr)
        expect(ra.returncode == 0, f"{name}: analyze_run accepts", ra.stderr)
    else:
        expect(rc.returncode == 1, f"{name}: cg_runcheck --verify rejects", rc.stdout + rc.stderr)
        expect(ra.returncode == 2, f"{name}: analyze_run rejects", ra.stdout + ra.stderr)
    # verification never rewrites the manifest
    mpath = os.path.join(d, "manifest.json")
    if action is not None and os.path.exists(mpath):
        with open(os.path.join(base, "manifest.json"), "rb") as a, open(mpath, "rb") as b:
            orig, now = a.read(), b.read()
        if "manifest" not in name:
            expect(orig == now, f"{name}: manifest left as it was")

# Audit S-01: the C sealing/verification and Python analysis reject mixed host evidence.
for kind in ("extra_ipc", "host_handler"):
    d = os.path.join(WORK, kind)
    shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(base, d)
    if kind == "extra_ipc":
        with open(os.path.join(d, "ipc.csv"), "w") as fh:
            fh.write("unexpected host transport file\n")
    else:
        path = os.path.join(d, "batches.csv")
        with open(path) as fh:
            lines = fh.readlines()
        cells = lines[1].rstrip("\n").split(",")
        cells[11] = "1"
        lines[1] = ",".join(cells) + "\n"
        with open(path, "w") as fh:
            fh.writelines(lines)
    rc = run([CHECK, "--verify", d, "--host"])
    ra = run(ANALYZE + [d, "--mode", "host"])
    expect(rc.returncode == 1 and ra.returncode == 2, kind + ": both reject existing evidence", rc.stdout + ra.stderr)
    os.remove(os.path.join(d, "manifest.json"))
    rc = run([CHECK, d, "--host"])
    expect(rc.returncode == 1, kind + ": C refuses to seal as COMPLETE", rc.stdout)
    if kind == "host_handler":
        ra = run(ANALYZE + [d, "--mode", "host", "--allow-incomplete"])
        expect(ra.returncode == 2, kind + ": Python rejects inconsistent handler even in diagnostic mode", ra.stderr)

# Structural defects, even without a valid seal. Synthetic local test copies.
for name, column, value in (("bad_matched", "matched", "999"), ("bad_pressure", "pressure", "2"),
                            ("bad_close_time", "closed_arrival_ns", "0"), ("bad_skew_bounds", "skew_lower_ns", str(2**64-1))):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(base, d)
    path = os.path.join(d, "windows.csv")
    with open(path) as fh: lines = fh.readlines()
    col = lines[0].strip().split(",").index(column)
    for i in range(1, len(lines)):
        cells = lines[i].strip().split(",")
        if cells[10] == "OK":
            cells[col] = value
            lines[i] = ",".join(cells) + "\n"
            break
    else: raise AssertionError("no OK window in fixture")
    with open(path, "w") as fh: fh.writelines(lines)
    ra = run(ANALYZE + [d, "--mode", "host", "--allow-incomplete"])
    expect(ra.returncode == 2 and ("inconsistent window" in ra.stderr or "invalid value" in ra.stderr),
           name + ": Python rejects invalid window semantics", ra.stderr)
    os.remove(os.path.join(d, "manifest.json"))
    rc = run([CHECK, d, "--host"])
    out = rc.stdout + rc.stderr
    # pressure=2 is already outside the column type (0|1), so the C type layer refuses it first
    expect(rc.returncode == 1 and ("inconsistent window fields" in out or "windows.csv: invalid value" in out),
           name + ": C refuses to seal invalid window semantics", out)

# V3.3 evidence columns: the verdict follows from status and evidence, pressure from the flags,
# COMPLETE iff no flag. Both validators reject each contradiction independently.
for name, column, value in (("bad_verdict", "verdict", "FAIL"), ("bad_evidence", "evidence", "PARTIAL"),
                            ("bad_flags", "evidence_flags", "16"), ("pressure_without_flag", "pressure", "1"),
                            ("unknown_on_closed", "evidence", "UNKNOWN"), ("early_close_on_ready", "evidence_flags", "8")):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(base, d)
    path = os.path.join(d, "windows.csv")
    with open(path) as fh: lines = fh.readlines()
    header = lines[0].strip().split(",")
    col = header.index(column)
    for i in range(1, len(lines)):
        cells = lines[i].strip().split(",")
        if cells[10] == "OK" and cells[11] == "READY" and cells[header.index("evidence")] == "COMPLETE":
            cells[col] = value
            lines[i] = ",".join(cells) + "\n"
            break
    else: raise AssertionError("no OK/READY/COMPLETE window in fixture")
    with open(path, "w") as fh: fh.writelines(lines)
    ra = run(ANALYZE + [d, "--mode", "host", "--allow-incomplete"])
    expect(ra.returncode == 2 and "windows.csv:" in ra.stderr, name + ": Python rejects an inconsistent verdict/evidence", ra.stderr)
    os.remove(os.path.join(d, "manifest.json"))
    rc = run([CHECK, d, "--host"])
    expect(rc.returncode == 1 and "inconsistent window fields" in (rc.stdout + rc.stderr), name + ": C refuses to seal an inconsistent verdict/evidence", rc.stdout + rc.stderr)

print(f"manifest verification tests: {failures} failed")
sys.exit(1 if failures else 0)
