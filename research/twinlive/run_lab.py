"""Regenerate checks, the scenario matrix and the offline browser report."""
import os
from pathlib import Path
import subprocess
import sys
import numpy as np

root = Path(__file__).resolve().parent


def run(*args, log=None):
    subprocess.run([sys.executable, *args], cwd=root, check=True,
                   stderr=log, env=dict(os.environ, PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1"))


if __name__ == "__main__":
    print("NumPy", np.__version__)
    with (root / "results/lab_tests.txt").open("w", encoding="utf-8") as tests:
        run("-m", "unittest", "discover", "-s", "tests/tools", "-v", log=tests)
    for tool in ("lab_stress", "lab_benchmark", "lab_report"):
        run("tools/" + tool + ".py")
    print(root / "lab.html")

