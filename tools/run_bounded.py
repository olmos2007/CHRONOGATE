#!/usr/bin/env python3
"""Bound a directly launched analysis process; no shell or process tree."""
import math
import subprocess
import sys


def main():
    if len(sys.argv) < 3:
        return 2
    try:
        seconds = float(sys.argv[1])
        if not math.isfinite(seconds) or not 0 < seconds <= 86400:
            return 2
        return subprocess.run(sys.argv[2:], timeout=seconds).returncode
    except subprocess.TimeoutExpired:
        print("analysis time budget exceeded", file=sys.stderr)
        return 124
    except (OSError, ValueError) as exc:
        print(f"cannot launch analysis: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
