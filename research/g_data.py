"""Stage G data: latency traces that pass through the real monitor (cg_host_sim, virtual time).

Each trace is one 100 Hz source for 30 s. The latency of frame k is
    base + change(k) + noise(k),
where noise is Gaussian (sigma 200 us) or, in the 'spiky' model, Gaussian plus rare spikes and change is one of
    none   no change;
    step   +delta from the onset frame;
    ramp   +slope * (k - onset) after the onset;
    jitter sigma multiplied by a factor after the onset.
The scenario is written as scenario.csv, replayed by cg_host_sim, and the age_ns of each ACCEPT event
(the monitor's own measurement) is the signal handed to the detectors."""
import csv
import os
import subprocess
import tempfile

import numpy as np

RATE_HZ = 100
PERIOD_NS = 10_000_000
DURATION_S = 30
N = RATE_HZ * DURATION_S
BASE_NS = 1_000_000
SIGMA_NS = 200_000
MAX_AGE_NS = 20_000_000          # the monitor's hard rule (g.conf)
HERE = os.path.dirname(os.path.abspath(__file__))
CONF = os.path.join(HERE, "g.conf")


NOISE = "gaussian"   # or "spiky": Gaussian plus rare scheduler spikes (1 % of frames, exponential, mean 1 ms)


def latencies(rng, kind, onset, magnitude, noise=None):
    k = np.arange(N)
    sigma = np.full(N, float(SIGMA_NS))
    change = np.zeros(N)
    after = k >= onset
    if kind == "step":
        change[after] = magnitude
    elif kind == "ramp":
        change[after] = magnitude * (k[after] - onset) / RATE_HZ      # magnitude in ns per second
    elif kind == "jitter":
        sigma[after] *= magnitude
    elif kind != "none":
        raise ValueError(kind)
    eps = rng.standard_normal(N) * sigma
    if (noise or NOISE) == "spiky":
        eps += (rng.random(N) < 0.01) * rng.exponential(1_000_000, N)
    lat = BASE_NS + change + eps
    return np.maximum(lat, 50_000).astype(np.int64)


def write_scenario(path, lat):
    capture = np.arange(N, dtype=np.int64) * PERIOD_NS
    send = capture + lat
    order = np.argsort(send, kind="stable")
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["send_offset_ns", "source_id", "boot_id", "sequence", "capture_offset_ns",
                    "uncertainty_ns", "fault", "fault_id"])
        for i in order:
            w.writerow([int(send[i]), 1, 1, int(i), int(capture[i]), 0, "", 0])


def run_monitor(sim, lat):
    """Replays the trace through cg_host_sim; returns the monitor's age_ns per sequence (NaN if absent)."""
    with tempfile.TemporaryDirectory() as d:
        scen = os.path.join(d, "scenario.csv")
        write_scenario(scen, lat)
        out = os.path.join(d, "run")
        r = subprocess.run([sim, "-c", CONF, "-s", scen, "-o", out, "-r", "g"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        if r.returncode != 0:
            raise RuntimeError("cg_host_sim failed: " + r.stderr[-400:])
        age = np.full(N, np.nan)
        with open(os.path.join(out, "events.csv"), newline="") as f:
            for row in csv.DictReader(f):
                if row["event_type"] == "ACCEPT" and row["source_id"] == "1":
                    age[int(row["sequence"])] = float(row["age_ns"])
        return age


def trace(sim, seed, kind, onset, magnitude, noise=None):
    rng = np.random.default_rng(seed)
    lat = latencies(rng, kind, onset, magnitude, noise)
    age = run_monitor(sim, lat) if sim else lat.astype(float)
    return lat, age
