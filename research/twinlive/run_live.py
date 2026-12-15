"""Reproduce the host-side checks from bundled captures. No network or QNX required."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import json
import numpy as np

ROOT = Path(__file__).resolve().parent


def run(*args, stdout=None, stderr=None):
    subprocess.run([sys.executable, *map(str, args)], cwd=ROOT, check=True,
                   env=dict(os.environ, PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1"),
                   stdout=stdout, stderr=stderr)


def main():
    print("Python", sys.version.split()[0], "NumPy", np.__version__)
    out = ROOT / "results"
    run("native/verify_native.py", "example/qnx_live", "--strict")
    with (out/"live_tests.txt").open("w", encoding="utf8") as log:
        run("-m", "unittest", "discover", "-s", "tests/tools", "-v", stderr=log)
    print((out / "live_tests.txt").read_text(encoding="utf8").strip().splitlines()[-3:])
    with tempfile.TemporaryDirectory() as folder:
        p = Path(folder) / "selected.csv"
        run("tools/avionics_sim.py", "twin", "example/twintarget", "--mode", "qnx",
            "--export-observations", p, "-o", out / "selected.json", stdout=subprocess.DEVNULL)
        if p.read_bytes() != (ROOT / "example/archive.csv").read_bytes():
            raise ValueError("archive observations differ")
    run("tools/six_replay.py")
    run("tools/live_checks.py")
    run("tools/live.py", "example/archive.csv", "-o", out/"archive.jsonl", stderr=subprocess.DEVNULL)
    run("tools/engine_stream.py", "example/qnx_live/coordinated.csv", "--evidence",
        "-o", out/"coordinated.json", stdout=subprocess.DEVNULL)
    extracts = ("engine1.csv", "engine2.csv", "additional/late1.csv", "additional/late2.csv")
    if all((ROOT / "field" / name).exists() for name in extracts):
        for script in ("validate_fdr", "additional/holdout", "causal"):
            run("field/"+script+".py", stdout=subprocess.DEVNULL)
    else:
        # the repository does not distribute the recorder extracts (field/README_RU.md, INTEGRATION.md):
        # the recorded field results are kept and used as they are
        print("field: recorder extracts absent, field/*.json kept as recorded")
    run("tools/live_report.py")
    print(ROOT / "live.html")


if __name__ == "__main__":
    main()

