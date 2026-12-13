#!/usr/bin/env python3
"""Runs the stage G experiments and writes research/results/g_results.json.

    g_run.py SIM [--quick] [--out FILE]

SIM is cg_host_sim (G1 replays every trace through the monitor). --quick runs reduced sizes as a smoke
test; the published numbers come from the full run. All seeds are fixed, so the full run is
reproducible."""
import argparse
import json
import os
import platform
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import g1_change  # noqa: E402
import g2_tda  # noqa: E402
import g3_thermal  # noqa: E402
import g4_router  # noqa: E402
import g5_diffusion  # noqa: E402
import g_data  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sim")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--out")
    a = ap.parse_args()
    q = a.quick
    res = {"schema": "chronogate.research_g/1", "quick": q, "python": platform.python_version(),
           "numpy": np.__version__}
    t = time.time()
    # the monitor reports exactly the injected latency as age (virtual time): check on one trace
    lat, age = g_data.trace(a.sim, 7, "step", 1500, 200_000)
    ok = ~np.isnan(age)
    res["monitor_age_check"] = {"accepted": int(ok.sum()), "frames": g_data.N,
                                "max_abs_diff_ns": float(np.abs(age[ok] - lat[ok]).max())}
    sizes = dict(n_cal=60, n_none=60, n_change=30) if q else {}
    res["g1"] = {nz: g1_change.run(a.sim, noise=nz, **sizes) for nz in ("gaussian", "spiky")}
    res["g2"] = g2_tda.run(n=20 if q else 200,
                           settings=[("sine", 1.0, "gaussian")] if q else None)
    res["g3"] = g3_thermal.run(n=20 if q else 200)
    res["g4"] = g4_router.run(**(dict(n_train=150, n_test=150) if q else {}))
    res["g5"] = g5_diffusion.run(steps=300 if q else 6000)
    res["seconds"] = round(time.time() - t, 1)
    out = a.out or os.path.join(os.path.dirname(os.path.abspath(__file__)), "results", "g_results.json")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(res, f, indent=1, sort_keys=True)
        f.write("\n")
    assert res["monitor_age_check"]["max_abs_diff_ns"] == 0.0
    print(f"g_run: wrote {out} in {res['seconds']} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
