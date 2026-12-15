#!/usr/bin/env python3
"""Temporal baselines benchmark (benchmarks/temporal_baselines/bench.py), CG-201.

    test_temporal_baselines.py SIM WORK

1. Hand-made windows: each baseline and the truth/score rules do what bench.py documents.
2. The whole benchmark with this build's cg_host_sim gives exactly the scores recorded on QNX
   (docs/qnx_evidence/2026-12-15_age_selection/bench.json: B0-B5, B5 = the age-consistency check on): the
   same recordings must give the same CHRONOGATE decisions on both platforms, with the check off and on,
   and the baselines must not drift unnoticed.
"""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "benchmarks", "temporal_baselines"))
import bench  # noqa: E402

MS = 1_000_000


def row(source, capture, send, true=None, unc=0, boot=1, seq=0):
    return {"source": source, "capture": capture, "send": send, "true": capture if true is None else true,
            "unc": unc, "boot": boot, "seq": seq}


def unit():
    ref = row(3, 100 * MS, 140 * MS, seq=1)
    imu = row(1, 101 * MS, 102 * MS, seq=10)
    imu_late = row(1, 139 * MS, 139 * MS + 500_000, seq=11)
    rad = row(2, 102 * MS, 107 * MS, seq=20)
    rows = [ref, imu, imu_late, rad]
    # B0 takes the last arrival (the IMU 39 ms after the reference): PASS, and unsafe by true times
    d, sel = bench.b0(ref, rows)
    assert d == "PASS" and sel[1] is imu_late and bench.score(d, sel, ref, "OK") == "unsafe_pass"
    # B1/B2/B3/truth: nearest stamps, safe
    for f in (bench.b1, bench.b2, bench.b3):
        d, sel = f(ref, rows)
        assert d == "PASS" and sel[1] is imu and bench.score(d, sel, ref, "OK") == "correct_pass", f
    assert bench.truth(ref, rows, rows) == "OK"
    # a wide declared uncertainty: B2 still PASS, B3 cannot bound the skew -> UNKNOWN (coverage loss)
    wide = dict(rad, unc=25 * MS)
    rows_w = [ref, imu, imu_late, wide]
    assert bench.b2(ref, rows_w)[0] == "PASS"
    d, sel = bench.b3(ref, rows_w)
    assert d == "UNKNOWN" and bench.score(d, sel, ref, "OK") == "coverage_loss"
    # the RADAR candidate lost in transport: truth MISSING; B1 and B3 FAIL (a loss reported as a timing
    # fault), B2 gives no output
    lost = [ref, imu, imu_late]
    assert bench.truth(ref, lost, rows) == "MISSING"
    assert bench.score(*bench.b1(ref, lost), ref, "MISSING") == "fail_on_missing"
    assert bench.b2(ref, lost)[0] == "UNKNOWN"
    assert bench.score(*bench.b3(ref, lost), ref, "MISSING") == "fail_on_missing"
    # the reference stamp is 25 ms ahead of its true time: BAD_TIME; a stamp-nearest selection is unsafe
    shifted = dict(ref, capture=125 * MS)
    imu2 = row(1, 125 * MS, 126 * MS, seq=12)
    rows_s = [shifted, imu, imu2, rad]
    assert bench.truth(shifted, rows_s, rows_s) == "BAD_TIME"
    assert not bench.safe(shifted, {1: imu2, 2: rad})
    # a wrong stamp that still leaves the data consistent is not an unsafe PASS
    assert bench.safe(dict(ref, capture=103 * MS), {1: imu, 2: rad})
    print("unit cases: ok")


def full(sim, work):
    out = os.path.join(work, "bench.json")
    r = subprocess.run([sys.executable, os.path.join(ROOT, "benchmarks", "temporal_baselines", "bench.py"),
                        os.path.join(ROOT, "corpus", "v1"), "--sim", sim, "--work", work, "--json", out],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    got = json.load(open(out))
    want = json.load(open(os.path.join(ROOT, "docs", "qnx_evidence", "2026-12-15_age_selection", "bench.json")))
    bad = []
    for name, t in want["trials"].items():
        g = got["trials"].get(name)
        if g is None:
            bad.append(f"{name}: missing")
            continue
        for key in ("truth", "scores"):
            if g[key] != t[key]:
                bad.append(f"{name} {key}: host {g[key]} vs QNX {t[key]}")
    assert not bad, "\n".join(bad)
    print(r.stdout.strip().splitlines()[-1])
    assert all(t["scores"].get("B5") for t in want["trials"].values()), "the record has no B5 scores"
    print(f"full benchmark: {len(want['trials'])} trials, B0-B5 scores identical to the QNX record")


def main():
    unit()
    if len(sys.argv) == 3:
        full(sys.argv[1], sys.argv[2])


if __name__ == "__main__":
    main()
