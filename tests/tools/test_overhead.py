#!/usr/bin/env python3
"""Smoke test of ci/overhead.c: same record count with and without recording, no loss when the ring
is drained every batch, counted loss when it is drained too rarely.   test_overhead.py OVERHEAD WORK"""
import os
import subprocess
import sys

BIN, WORK = sys.argv[1:3]
os.makedirs(WORK, exist_ok=True)


def run(*args):
    out = subprocess.run([BIN, *map(str, args), WORK], capture_output=True, text=True, check=True).stdout
    return dict(kv.split("=") for kv in out.split()[1:])


off, on, rare = run(0, 30000, 1), run(1, 30000, 1), run(1, 30000, 4096)
ok = off["records"] == on["records"] and on["dropped"] == "0"
ok &= int(rare["dropped"]) > 0 and int(rare["records"]) + int(rare["dropped"]) == int(on["records"])
print(("ok   " if ok else "FAIL ") + f"records {off['records']} counted = {on['records']} recorded (0 dropped); "
      f"drained every 4096: {rare['records']} written + {rare['dropped']} dropped")
sys.exit(0 if ok else 1)
