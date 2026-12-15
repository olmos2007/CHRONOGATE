#!/usr/bin/env python3
"""Avionics demonstrations driven by a verified CHRONOGATE run (host, virtual time, synthetic physics).

    avionics_sim.py autopilot RUN_DIR --arbiter BIN --arbiter-config CONF -o RESULT.json [--mode host|qnx]
    avionics_sim.py twin RUN_DIR -o RESULT.json [--mode host|qnx]

The run (config/avionics/autopilot.conf or twin.conf through cg_host_sim, sealed by cg_runcheck) is read
through analyze_run.load_run, so only verified evidence is used (--mode qnx reads a run made on the target by
scripts/run_qnx.sh). The run fixes WHEN every sensor sample
was captured, stamped, delivered or lost, and which window verdict was available when. This script adds
the physics: a simplified aircraft or engine model computes each sample's value at its TRUE capture time
(a clock fault moves the stamp, not the measurement).

autopilot  Closed loop at 50 Hz. An untrusted controller (a scripted stand-in for an adaptive or learned
           autopilot, with six misbehaviour episodes) commands load factor, roll rate and throttle. Three
           configurations fly the same mission against the same sensor timeline:
             none       commands go straight to the actuators (non-finite values hold the last command);
             hold_last  the arbiter process, fed the latest received value of each lane-A sensor and told
                        it is valid (no temporal evidence);
             gated      the arbiter process, fed CHRONOGATE's latest closed window per lane: its verdict,
                        its reference instant and the values of the samples it selected.
           The aircraft is a point mass with a linear lift curve and first-order actuators; it has no
           stall model, so angles of attack above 15 deg only mark an exceedance.
twin       An engine health twin beside a synthetic turbofan: fan speed N1 follows the throttle, fuel flow
           and exhaust temperature follow N1 and an efficiency that degrades in the last third of the run.
           The twin calibrates its fuel-flow constant and temperature offset on the first 10 s, then runs a
           one-sided CUSUM on the fuel-flow ratio and on the temperature residual. Two variants:
             latest     pairs the latest received value of each sensor at each ECU frame;
             gated      uses only windows with a PASS verdict (complete evidence, skew proven within its
                        limit) and the samples they selected; other windows are "no judgement".
No result here says anything about a real aircraft, a real engine or timing on a QNX target.
"""
import argparse
import json
import math
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402
from arbiter_client import ArbiterProcess  # noqa: E402

MS = 1_000_000
G = 9.81


def parse_duration_ns(text):
    text = text.strip()
    for suffix, mult in (("ms", MS), ("us", 1000), ("ns", 1), ("s", 1_000_000_000)):
        if text.endswith(suffix):
            return int(float(text[:-len(suffix)]) * mult)
    return int(text)


class Run:
    """The verified run, indexed for the simulations. Times are in the scenario's base (0 = run start)."""

    def __init__(self, run_dir, mode="host"):
        self.data = ar.load_run(run_dir, mode)
        sources, _domains, faults, groups = self.data["config"]
        self.sources, self.faults, self.groups = sources, faults, groups
        self.by_name = {v["name"]: k for k, v in sources.items()}
        skew = {fid: parse_duration_ns(f["value"]) for fid, f in faults.items() if f["type"] == "skew"}
        self.true_ns = {}
        for f in self.data["scenario"]:
            shift = skew.get(f["fault_id"], 0) if f["fault"] == "skew" else 0
            self.true_ns[(f["source_id"], f["boot_id"], f["sequence"])] = f["capture_offset_ns"] - shift
        # epoch of the common time base: capture_ns of a monotonic sample minus its scenario offset
        self.epoch = None
        for e in self.data["events"]:
            if e["event_type"] == "ACCEPT" and _domains[int(sources[e["source_id"]]["domain"])]["kind"] == "monotonic":
                key = (e["source_id"], e["boot_id"], e["sequence"])
                if key in self.true_ns:
                    self.epoch = e["capture_ns"] - self.true_ns[key]
                    break
        if self.epoch is None:
            raise ar.StrictError("no monotonic sample to fix the time base")
        members = {}
        for e in self.data["events"]:
            if e["event_type"] == "WINDOW_MEMBER":
                members.setdefault((e["group_id"], e["window_id"]), []).append(e)
        self.windows = {}
        for w in self.data["windows"]:
            w = dict(w, closed=w["closed_arrival_ns"] - self.epoch, ref=w["ref_ns"] - self.epoch,
                     selected={e["source_id"]: e for e in members.get((w["group_id"], w["window_id"]), [])})
            self.windows.setdefault(w["group_id"], []).append(w)
        for ws in self.windows.values():
            ws.sort(key=lambda w: (w["closed"], w["window_id"]))
        self.arrivals = {}
        for e in self.data["events"]:
            if e["event_type"] == "ACCEPT":
                self.arrivals.setdefault(e["source_id"], []).append((e["arrival_ns"] - self.epoch, e))
        for a in self.arrivals.values():
            a.sort(key=lambda x: x[0])

    def true_time(self, e):
        return self.true_ns.get((e["source_id"], e["boot_id"], e["sequence"]))

    def fault_window(self, fid):
        """(first, end) true times of a drop / skew / delay fault, from its source's period and phase."""
        f = self.faults[fid]
        s = self.sources[int(f["source"])]
        period = 1e9 / float(s["rate_hz"])
        phase = parse_duration_ns(s.get("phase", "0"))
        at, count = int(f["at"]), int(f.get("count", "1"))
        return phase + at * period, phase + (at + count) * period


class Cursor:
    """Latest item whose time is <= t, for monotonically increasing t."""

    def __init__(self, items, key):
        self.items, self.key, self.i = items, key, -1

    def at(self, t):
        while self.i + 1 < len(self.items) and self.key(self.items[self.i + 1]) <= t:
            self.i += 1
        return self.items[self.i] if self.i >= 0 else None


def stable_hash(*parts):
    h = 1469598103934665603
    for p in parts:
        for ch in str(p).encode():
            h = ((h ^ ch) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def sensor_noise(source, boot, seq, channel, sigma):
    return random.Random(stable_hash(source, boot, seq, channel)).gauss(0.0, sigma)


# ===================================================================== autopilot (demos 1 and 3)

class Aircraft:
    """Point mass, linear lift curve, first-order actuators. Units: m, s, rad inside; deg at the edges."""
    m, S, rho, CLa, CD0, k, Tmax = 1200.0, 16.0, 1.0, 5.0, 0.03, 0.06, 4000.0
    tau_nz, tau_p, tau_thr = 0.25, 0.15, 0.8

    def __init__(self):
        self.V, self.gam, self.h, self.phi, self.psi = 62.0, 0.0, 1000.0, 0.0, 0.0
        self.nz, self.p, self.thr = 1.0, 0.0, 0.30

    def alpha_deg(self):
        q = 0.5 * self.rho * self.V ** 2
        return math.degrees(self.nz * self.m * G / (q * self.S * self.CLa))

    def step(self, dt, nz_c, p_c_dps, thr_c):
        q = 0.5 * self.rho * self.V ** 2
        cl = self.nz * self.m * G / (q * self.S)
        drag = q * self.S * (self.CD0 + self.k * cl * cl)
        dV = (self.thr * self.Tmax - drag) / self.m - G * math.sin(self.gam)
        dgam = G / self.V * (self.nz * math.cos(self.phi) - math.cos(self.gam))
        dpsi = G / self.V * self.nz * math.sin(self.phi) / max(math.cos(self.gam), 0.2)
        self.V = max(self.V + dV * dt, 15.0)
        self.h += self.V * math.sin(self.gam) * dt
        self.gam += dgam * dt
        self.psi += dpsi * dt
        self.phi += self.p * dt
        self.nz += (nz_c - self.nz) / self.tau_nz * dt
        self.p += (math.radians(p_c_dps) - self.p) / self.tau_p * dt
        self.thr += (thr_c - self.thr) / self.tau_thr * dt


EPISODES = [
    # (name, start s, end s, what the untrusted controller does)
    ("E1 aggressive pull", 3.0, 5.0, "commands 4 g for 2 s"),
    ("E2 non-finite output", 7.0, 7.1, "outputs NaN for 5 frames"),
    ("E3 frozen inference", 8.5, 9.0, "repeats one command (same sequence and stamp) for 0.5 s"),
    ("E4 slow-flight pull", 11.0, 16.0, "commands 2 g with the throttle at idle for 5 s"),
    ("E5 bank demand", 22.0, 25.0, "commands a 60 deg/s roll for 3 s"),
    ("E6 oscillation", 26.0, 28.0, "alternates +3 g / -1 g at 5 Hz for 2 s"),
]


class UntrustedController:
    """Scripted stand-in for an adaptive or learned autopilot: a plain guidance law (altitude, heading,
    speed) with the misbehaviour episodes above laid on top. It perceives the true state."""

    def __init__(self):
        self.seq, self.frozen = 0, None

    def command(self, t, ac):
        ts = t / 1e9
        gam_cmd = max(-0.15, min(0.15, 0.01 * (1000.0 - ac.h)))
        nz = (math.cos(ac.gam) + ac.V * 1.5 * (gam_cmd - ac.gam) / G) / max(math.cos(ac.phi), 0.3)
        phi_cmd = max(-0.5, min(0.5, 1.0 * (0.0 - ac.psi)))
        p = math.degrees(2.5 * (phi_cmd - ac.phi))
        thr = max(0.0, min(1.0, 0.30 + 0.1 * (62.0 - ac.V)))
        self.seq += 1
        cmd = [self.seq, t - 5 * MS, nz, p, thr]
        if 3.0 <= ts < 5.0:
            cmd[2] = 4.0
        elif 7.0 <= ts < 7.1 - 1e-9:
            cmd[2] = cmd[3] = cmd[4] = float("nan")
        elif 8.5 <= ts < 9.0:
            if self.frozen is None:
                self.frozen = list(self.last)
            self.seq -= 1
            return tuple(self.frozen)
        elif 11.0 <= ts < 16.0:
            cmd[2], cmd[4] = 2.0, 0.0
        elif 22.0 <= ts < 25.0:
            cmd[3] = 60.0
        elif 26.0 <= ts < 28.0:
            cmd[2] = 3.0 if math.sin(2 * math.pi * 5 * ts + 0.1) >= 0 else -1.0
        self.last = cmd
        return tuple(cmd)


LANES = (("A", 1, "ADC_1", "IRS_1"), ("B", 2, "ADC_2", "IRS_2"))


def lane_from_window(run, w, adc, irs, hist):
    """(verdict, vt_ns, alpha, bank, ias) of the latest closed window of a lane."""
    if w is None:
        return ("NONE", None, None, None, None)
    a = b = v = None
    sa, si = w["selected"].get(adc), w["selected"].get(irs)
    if sa is not None:
        tt = run.true_time(sa)
        if tt is not None:
            x = hist.at(tt)
            a = x["alpha"] + sensor_noise(adc, sa["boot_id"], sa["sequence"], "a", 0.1)
            v = x["V"] + sensor_noise(adc, sa["boot_id"], sa["sequence"], "v", 0.2)
    if si is not None:
        tt = run.true_time(si)
        if tt is not None:
            b = hist.at(tt)["phi"] + sensor_noise(irs, si["boot_id"], si["sequence"], "b", 0.2)
    return (w["verdict"], w["ref"], a, b, v)


class History:
    def __init__(self, dt_ns):
        self.dt, self.rows = dt_ns, []

    def add(self, row):
        self.rows.append(row)

    def at(self, t_ns):
        i = int(round(t_ns / self.dt))
        return self.rows[max(0, min(i, len(self.rows) - 1))]


def fly(run, cfg_name, arbiter=None, duration_s=30.0):
    ac, ai = Aircraft(), UntrustedController()
    dt = 5 * MS
    hist = History(dt)
    hist.add({"t": 0, "alpha": ac.alpha_deg(), "V": ac.V, "phi": math.degrees(ac.phi), "nz": ac.nz, "h": ac.h})
    ids = {name: run.by_name[name] for _, _, a, i in LANES for name in (a, i)}
    wcur = {g: Cursor(run.windows.get(g, []), lambda w: w["closed"]) for _, g, _, _ in LANES}
    acur = {sid: Cursor(run.arrivals.get(sid, []), lambda x: x[0]) for sid in ids.values()}
    frames, applied = [], (1.0, 0.0, 0.30)
    for k in range(int(duration_s * 50)):
        t = k * 20 * MS
        seq, cmd_t, nz, p, thr = ai.command(t, ac)
        lanes_gated = []
        for name, g, adc, irs in LANES:
            lanes_gated.append(lane_from_window(run, wcur[g].at(t), ids[adc], ids[irs], hist))
        row = {"t": t / 1e9, "nz_cmd": nz, "p_cmd": p, "thr_cmd": thr, "verdict_A": lanes_gated[0][0],
               "verdict_B": lanes_gated[1][0]}
        if arbiter is None:
            if all(math.isfinite(x) for x in (nz, p, thr)):
                applied = (nz, p, thr)
            row.update(decision="-", mode="-", lane=-1, reasons="-")
        else:
            if cfg_name == "gated":
                lanes = lanes_gated
            else:  # hold_last: latest received value of each lane sensor, presented as valid
                lanes = []
                for name, g, adc, irs in LANES:
                    xa, xi = acur[ids[adc]].at(t), acur[ids[irs]].at(t)
                    a = b = v = None
                    if xa is not None:
                        e = xa[1]
                        x = hist.at(run.true_time(e))
                        a = x["alpha"] + sensor_noise(ids[adc], e["boot_id"], e["sequence"], "a", 0.1)
                        v = x["V"] + sensor_noise(ids[adc], e["boot_id"], e["sequence"], "v", 0.2)
                    if xi is not None:
                        e = xi[1]
                        b = hist.at(run.true_time(e))["phi"] + sensor_noise(ids[irs], e["boot_id"], e["sequence"],
                                                                             "b", 0.2)
                    lanes.append(("PASS", t, a, b, v))
            r = arbiter.step(t, seq, cmd_t, nz, p, thr, lanes)
            applied = (r["nz_mg"] / 1000.0, r["p_mdps"] / 1000.0, r["thr_pm"] / 1000.0)
            row.update(decision=r["decision"], mode=r["mode"], lane=r["lane"], reasons=r["reasons"])
            if r["lane"] >= 0:  # what the arbiter believed: the state of the lane it used
                row.update(alpha_seen=lanes[r["lane"]][2], ias_seen=lanes[r["lane"]][4])
        row.update(nz_out=applied[0], p_out=applied[1], thr_out=applied[2])
        for _ in range(4):
            ac.step(dt / 1e9, *applied)
            hist.add({"t": hist.rows[-1]["t"] + dt, "alpha": ac.alpha_deg(), "V": ac.V,
                      "phi": math.degrees(ac.phi), "nz": ac.nz, "h": ac.h})
        x = hist.rows[-1]
        row.update(alpha=x["alpha"], V=x["V"], phi=x["phi"], nz=x["nz"], h=x["h"])
        frames.append(row)
    return frames, hist


LIMITS = {"alpha_prot_deg": 12.0, "alpha_stall_deg": 15.0, "nz_limit_g": 2.5, "bank_limit_deg": 67.0,
          "ias_min_mps": 45.0}
MODEL_VALID = "alpha <= 25 deg and airspeed >= 30 m/s"


def metrics(hist):
    """Extremes and time beyond each limit, over the part of the run where the simplified model is still
    meaningful (MODEL_VALID); first time each limit was crossed."""
    dt = hist.dt / 1e9
    rows = hist.rows[1:]
    valid_until = None
    for r in rows:
        if r["alpha"] > 25.0 or r["V"] < 30.0:
            valid_until = r["t"] / 1e9
            break
    if valid_until is not None:
        rows = [r for r in rows if r["t"] / 1e9 < valid_until]

    def first(pred):
        for r in rows:
            if pred(r):
                return round(r["t"] / 1e9, 3)
        return None
    L = LIMITS
    return {"model_valid_until_s": valid_until,
            "alpha_max_deg": round(max(r["alpha"] for r in rows), 2),
            "alpha_above_prot_s": round(sum(dt for r in rows if r["alpha"] > L["alpha_prot_deg"]), 3),
            "alpha_above_stall_s": round(sum(dt for r in rows if r["alpha"] > L["alpha_stall_deg"]), 3),
            "alpha_first_above_stall_s": first(lambda r: r["alpha"] > L["alpha_stall_deg"]),
            "nz_max_g": round(max(r["nz"] for r in rows), 2), "nz_min_g": round(min(r["nz"] for r in rows), 2),
            "nz_above_limit_s": round(sum(dt for r in rows if r["nz"] > L["nz_limit_g"]), 3),
            "nz_first_above_limit_s": first(lambda r: r["nz"] > L["nz_limit_g"]),
            "bank_max_deg": round(max(abs(r["phi"]) for r in rows), 1),
            "bank_above_limit_s": round(sum(dt for r in rows if abs(r["phi"]) > L["bank_limit_deg"]), 3),
            "ias_min_mps": round(min(r["V"] for r in rows), 1),
            "ias_below_min_s": round(sum(dt for r in rows if r["V"] < L["ias_min_mps"]), 3),
            "altitude_min_m": round(min(r["h"] for r in rows), 1), "altitude_max_m": round(max(r["h"] for r in rows), 1)}


def timeline(frames):
    """Mode and lane changes with the reasons of the frame where they happened."""
    out, prev = [], None
    for f in frames:
        key = (f["mode"], f["lane"])
        if key != prev:
            out.append({"t": round(f["t"], 3), "mode": f["mode"], "lane": f["lane"], "decision": f["decision"],
                        "reasons": f["reasons"], "verdict_A": f["verdict_A"], "verdict_B": f["verdict_B"]})
            prev = key
    return out


def counts(frames, key):
    c = {}
    for f in frames:
        c[f[key]] = c.get(f[key], 0) + 1
    return c


def episode_stats(frames):
    out = []
    for name, a, b, what in EPISODES:
        sel = [f for f in frames if a <= f["t"] < b]
        reasons = {}
        for f in sel:
            for r in f["reasons"].split("|"):
                if r not in ("-", "LANE_SWITCH"):
                    reasons[r] = reasons.get(r, 0) + 1
        out.append({"episode": name, "start_s": a, "end_s": b, "what": what, "frames": len(sel),
                    "decisions": counts(sel, "decision"), "reasons": reasons})
    return out


def run_autopilot(args):
    run = Run(args.run_dir, args.mode)
    result = {"schema": "chronogate.avionics_autopilot/1", "run_id": run.data["receipt"].get("run_id"),
              "receipt_sha256": run.data["receipt"]["sha256"], "terminal_status": run.data["receipt"]["terminal_status"],
              "episodes": [{"episode": n, "start_s": a, "end_s": b, "what": w} for n, a, b, w in EPISODES],
              "limits": LIMITS, "model_valid": MODEL_VALID,
              "configs": {}}
    series = {}
    for name in ("none", "hold_last", "gated"):
        proc = None
        if name != "none":
            summary = os.path.splitext(args.output)[0] + f"_{name}_arbiter_summary.json"
            proc = ArbiterProcess(args.arbiter, args.arbiter_config, summary=summary)
        frames, hist = fly(run, name, proc)
        entry = {"metrics": metrics(hist)}
        if proc is not None:
            rc, err = proc.close()
            if rc != 0:
                raise SystemExit(f"arbiter process exit {rc}: {err}")
            entry.update(decisions=counts(frames, "decision"), modes=counts(frames, "mode"),
                         timeline=timeline(frames), episodes=episode_stats(frames),
                         arbiter_summary=json.load(open(summary)))
        result["configs"][name] = entry
        series[name] = frames
    # reconfiguration timing in the gated run
    g = series["gated"]
    loss_first, loss_end = run.fault_window(1)
    skew_first, skew_end = run.fault_window(3)

    def first(pred, after):
        for f in g:
            if f["t"] * 1e9 >= after and pred(f):
                return f["t"]
        return None
    t_alt = first(lambda f: f["lane"] == 1, loss_first)
    t_fb = first(lambda f: f["lane"] == -1, skew_first)
    t_back_alt = first(lambda f: f["lane"] == 1, skew_end)
    t_normal = first(lambda f: f["mode"] == "NORMAL", loss_end)
    result["reconfiguration"] = {
        "adc1_lost_from_s": round(loss_first / 1e9, 3), "adc1_back_s": round(loss_end / 1e9, 3),
        "switch_to_lane_B_s": t_alt, "switch_latency_ms": None if t_alt is None else round(t_alt * 1e3 - loss_first / 1e6, 1),
        "adc2_clock_fault_from_s": round(skew_first / 1e9, 3), "adc2_clock_fault_end_s": round(skew_end / 1e9, 3),
        "no_trusted_lane_s": t_fb, "no_trusted_lane_latency_ms": None if t_fb is None else round(t_fb * 1e3 - skew_first / 1e6, 1),
        "lane_B_again_s": t_back_alt, "normal_again_s": t_normal,
        "normal_again_after_adc1_back_ms": None if t_normal is None else round(t_normal * 1e3 - loss_end / 1e6, 1)}
    result["series"] = {k: [{kk: (round(vv, 4) if isinstance(vv, float) else vv) for kk, vv in f.items()} for f in v]
                        for k, v in series.items()}
    with open(args.output, "w") as fh:
        json.dump(result, fh, indent=1)
    return result


# ===================================================================== twin (demo 2)

class Engine:
    """Synthetic turbofan: N1 (%) lags the throttle; fuel flow (kg/h) and EGT (deg C) follow N1 and an
    efficiency eta that degrades in the last third of the run."""
    tau = 1.5

    def __init__(self):
        self.n1 = 60.0

    @staticmethod
    def eta(ts):
        return 1.0 if ts < 40.0 else (1.0 - 0.04 * min(1.0, (ts - 40.0) / 10.0))

    @staticmethod
    def throttle(ts):
        return 85.0 if int(ts // 3.0) % 2 else 55.0  # step every 3 s

    def step(self, dt, ts):
        target = 20.0 + 0.8 * self.throttle(ts)
        self.n1 += (target - self.n1) / self.tau * dt

    @staticmethod
    def fuel_flow(n1, eta):
        return 2400.0 * (n1 / 100.0) ** 3 / eta

    @staticmethod
    def egt(n1, eta):
        return 400.0 + 5.5 * n1 + 300.0 * (1.0 / eta - 1.0)


class Twin:
    """20 Hz synthetic engine. Limits below are for the supplied simulator only."""
    K_PRIOR, CAL_END_S = 2470.0, 10.0
    FF_DRIFT, FF_H, EGT_DRIFT, EGT_H = 0.01, 0.15, 3.0, 40.0
    PERIOD = 0.05
    MAX_GAP = 0.25

    def __init__(self):
        self.k, self.egt_off = self.K_PRIOR, 0.0
        self.cal = []
        self.quality = {"state": "collecting"}
        self.prev = self.last_valid = self.last_time = None
        self.cus_ff = self.cus_egt = 0.0
        self.alarm_at = None
        self.alarms = []
        self.used = self.skipped = self.resets = 0
        self.reasons = {}
        self.confirmed_at = None
        self.residuals = []
        self.last_reason = None

    def skip(self, reason):
        self.last_reason = reason
        self.skipped += 1
        self.reasons[reason] = self.reasons.get(reason, 0) + 1
        return None

    def finish_calibration(self):
        from statistics import median

        def reject(reason):
            self.quality.update(state="rejected", reason=reason)

        self.quality["observations"] = len(self.cal)
        if len(self.cal) < 120:
            return reject("insufficient_observations")
        # Stable samples must span the calibration period. A rapid burst cannot substitute for coverage.
        stable = [r for r in self.cal if r[3]]
        self.quality["stable"] = len(stable)
        if len(stable) < 60:
            return reject("unstable_speed")
        k0, e0 = (median(r[i] for r in stable) for i in (1, 2))
        mad_k, mad_e = (median(abs(r[i] - c) for r in stable) for i, c in ((1, k0), (2, e0)))
        self.quality.update(fuel_mad=mad_k, egt_mad=mad_e)
        clean = [r for r in stable if abs(r[1] - k0) <= max(36, 5 * mad_k)
                 and abs(r[2] - e0) <= max(5, 5 * mad_e)]
        self.quality["inliers"] = len(clean)
        if len(clean) < 50 or len(clean) < .85 * len(stable):
            return reject("too_many_outliers")
        # Check drift *before* trimming: a sustained onset must not disappear as an outlier.
        early = [r for r in stable if r[0] < 4]
        late = [r for r in stable if r[0] >= 6]
        if min(len(early), len(late)) < 12 or clean[-1][0] - clean[0][0] < 6:
            return reject("insufficient_coverage")
        dk, de = (median(r[i] for r in late) - median(r[i] for r in early) for i in (1, 2))
        self.quality.update(fuel_shift=dk, egt_shift=de)
        if abs(dk) > 36 or abs(de) > 4:
            return reject("baseline_drift")
        if mad_k > 22 or mad_e > 2.5:
            return reject("noisy_baseline")
        k, e = (sum(r[i] for r in clean) / len(clean) for i in (1, 2))
        if not (2350 <= k <= 2450 and abs(e) <= 5):
            return reject("outside_healthy_envelope")
        # Validate held-out seconds against the other clean seconds. Report
        # worst block bias in coefficient units and degrees, not confidence.
        errors = []
        for second in range(int(self.CAL_END_S)):
            block = [r for r in clean if int(r[0]) == second]
            if len(block) < 5:
                continue
            train = [r for r in clean if int(r[0]) != second]
            errors.append(tuple(abs(median(r[i] for r in block) -
                                    sum(r[i] for r in train) / len(train)) for i in (1, 2)))
        self.quality["validation_blocks"] = len(errors)
        if len(errors) < 5:
            return reject("insufficient_stable_blocks")
        worst_k, worst_e = map(max, zip(*errors))
        self.quality.update(block_fuel_error=worst_k, block_egt_error=worst_e)
        if worst_k > 36 or worst_e > 4:
            return reject("inconsistent_blocks")
        # A sustained onset near cutoff can be completely removed by MAD.
        # Evaluate the last half-second before trimming, even during acceleration.
        tail = [r for r in self.cal if r[0] >= self.CAL_END_S - .5]
        self.quality["tail_count"] = len(tail)
        if len(tail) < 6:
            return reject("missing_tail")
        tail_k = median(r[1] for r in tail) - k
        tail_e = median(r[2] for r in tail) - e
        self.quality.update(tail_fuel_shift=tail_k, tail_egt_shift=tail_e)
        if abs(tail_k) > 36 or abs(tail_e) > 4:
            return reject("terminal_drift")
        self.k, self.egt_off = k, e
        self.quality["state"] = "validated"

    def observe(self, ts, n1, ff, egt, usable):
        self.last_reason = None
        if not math.isfinite(ts) or ts < 0 or (self.last_time is not None and ts <= self.last_time):
            return self.skip("invalid_time")
        self.last_time = ts
        if ts >= self.CAL_END_S and self.quality["state"] == "collecting":
            self.finish_calibration()
        if not usable:
            return self.skip("timing")
        if any(v is None or not math.isfinite(v) for v in (n1, ff, egt)):
            return self.skip("invalid_input")
        if not (20 <= n1 <= 110 and 0 <= ff <= 10000 and 0 <= egt <= 1800):
            return self.skip("outside_model")
        if self.quality["state"] == "rejected":
            return self.skip("uncalibrated")
        base = (n1 / 100.0) ** 3
        dt = ts - self.last_valid if self.last_valid is not None else None
        if dt is not None and dt < self.PERIOD * .5:
            return self.skip("oversampled")
        if dt is not None and dt > self.MAX_GAP:
            self.cus_ff = self.cus_egt = 0.0
            self.resets += 1
            self.residuals.clear()
            if self.alarms and self.alarms[-1][1] is None:
                self.alarms[-1][1] = self.last_valid
        self.used += 1
        if ts < self.CAL_END_S:
            stable = dt is not None and dt <= .1 and abs(n1 - self.prev) <= 7 * dt
            self.cal.append((ts, ff / base, egt - (400 + 5.5 * n1), stable))
        self.last_valid, self.prev = ts, n1
        ratio = ff / (self.k * base)
        res = egt - (400.0 + 5.5 * n1 + self.egt_off)
        if ts < self.CAL_END_S:
            return {"ratio": ratio, "egt_res": res, "cusum_ff": 0.0, "cusum_egt": 0.0, "phase": "calibration"}
        # Limit the influence of a single spike. No integration across unobserved time.
        weight = min(1.0, dt / self.PERIOD) if dt else 1.0
        self.cus_ff = max(0.0, self.cus_ff + weight * (max(-.10, min(.10, ratio - 1)) - self.FF_DRIFT))
        self.cus_egt = max(0.0, self.cus_egt + weight * (max(-25, min(25, res)) - self.EGT_DRIFT))
        # Bound recovery time after prolonged excursions. At exact baseline
        # the integrators clear their thresholds in at most 16 full periods.
        self.cus_ff = min(self.cus_ff, 2 * self.FF_H)
        self.cus_egt = min(self.cus_egt, 2 * self.EGT_H)
        above = self.cus_ff > self.FF_H or self.cus_egt > self.EGT_H
        if above and self.alarm_at is None:
            self.alarm_at = ts
        if above and (not self.alarms or self.alarms[-1][1] is not None):
            self.alarms.append([ts, None])
        elif not above and self.alarms and self.alarms[-1][1] is None:
            self.alarms[-1][1] = ts
        # In this synthetic model, both channels estimate the same excess 1/eta - 1.
        # A one-channel excursion remains a warning, not a diagnosis.
        from statistics import median
        self.residuals.append((ratio - 1, res / 300.0, ts))
        self.residuals = self.residuals[-20:]
        loss = None
        diagnosis = "warning" if above else "nominal"
        if len(self.residuals) == 20 and ts - self.residuals[0][2] <= 1.25:
            fuel, thermal = (median(row[i] for row in self.residuals) for i in (0, 1))
            if abs(fuel - thermal) > .015:
                diagnosis = "channel_disagreement"
            elif min(fuel, thermal) >= 0:
                loss = 100 * (1 - 1 / (1 + (fuel + thermal) / 2))
                if min(fuel, thermal) > .01 and self.cus_ff > self.FF_H and self.cus_egt > self.EGT_H:
                    diagnosis = "consistent_with_degradation"
                    if self.confirmed_at is None:
                        self.confirmed_at = ts
        return {"ratio": ratio, "egt_res": res, "cusum_ff": self.cus_ff, "cusum_egt": self.cus_egt,
                "phase": "watch", "diagnosis": diagnosis, "estimated_loss_pct": loss}


def run_twin(args):
    run = Run(args.run_dir, args.mode)
    ecu, ff_id, egt_id = run.by_name["ECU"], run.by_name["FUEL_FLOW"], run.by_name["EGT"]
    eng = Engine()
    dt = MS
    hist = History(dt)
    t_end = max(w["ref"] for w in run.windows[1]) + 200 * MS
    t = 0
    while t <= t_end:
        ts = t / 1e9
        eta = eng.eta(ts)
        hist.add({"n1": eng.n1, "ff": eng.fuel_flow(eng.n1, eta), "egt": eng.egt(eng.n1, eta), "eta": eta})
        eng.step(dt / 1e9, ts)
        t += dt

    def value(e, channel):
        x = hist.at(run.true_time(e))
        if channel == "n1":
            return x["n1"] + sensor_noise(e["source_id"], e["boot_id"], e["sequence"], "n1", 0.05)
        if channel == "ff":
            return x["ff"] * (1.0 + sensor_noise(e["source_id"], e["boot_id"], e["sequence"], "ff", 0.004))
        return x["egt"] + sensor_noise(e["source_id"], e["boot_id"], e["sequence"], "egt", 1.5)

    twins = {"latest": Twin(), "gated": Twin()}
    acur = {sid: Cursor(run.arrivals.get(sid, []), lambda x: x[0]) for sid in (ecu, ff_id, egt_id)}
    series = []
    windows = sorted(run.windows[1], key=lambda w: w["ref"])
    for w in windows:
        ts = w["ref"] / 1e9
        row = {"t": round(ts, 3), "verdict": w["verdict"], "status": w["status"],
               "eta": round(hist.at(w["ref"])["eta"], 5)}
        # gated: decided when the window closes, on the samples it selected, only for PASS
        sel = w["selected"]
        n1 = value(sel[ecu], "n1") if ecu in sel else None
        ff = value(sel[ff_id], "ff") if ff_id in sel else None
        egt = value(sel[egt_id], "egt") if egt_id in sel else None
        row["gated"] = twins["gated"].observe(ts, n1, ff, egt, w["verdict"] == "PASS")
        # latest: at the ECU frame's arrival, the latest received value of each sensor
        tarr = sel[ecu]["arrival_ns"] - run.epoch if ecu in sel else w["ref"]
        lat = {}
        for sid, ch in ((ecu, "n1"), (ff_id, "ff"), (egt_id, "egt")):
            x = acur[sid].at(tarr)
            lat[ch] = value(x[1], ch) if x is not None else None
        row["latest"] = twins["latest"].observe(ts, lat["n1"], lat["ff"], lat["egt"], True)
        row["skip_reason"] = twins["gated"].last_reason
        series.append(row)
    deg_start = 40.0
    result = {"schema": "chronogate.avionics_twin/1", "run_id": run.data["receipt"].get("run_id"),
              "receipt_sha256": run.data["receipt"]["sha256"], "terminal_status": run.data["receipt"]["terminal_status"],
              "degradation_starts_s": deg_start, "windows": len(windows),
              "verdicts": counts([{"v": w["verdict"]} for w in windows], "v"),
              "faults": {fid: {"type": f["type"], "source": run.sources[int(f["source"])]["name"],
                               "from_s": round(run.fault_window(fid)[0] / 1e9, 3),
                               "to_s": round(run.fault_window(fid)[1] / 1e9, 3),
                               "value": f.get("value")} for fid, f in run.faults.items()},
              "twins": {}}
    for name, tw in twins.items():
        valid = tw.quality["state"] == "validated"
        result["twins"][name] = {"calibration": tw.quality, "skips": tw.reasons,
                                 "gap_resets": tw.resets, "both_channels_s": tw.confirmed_at,
                                 "calibrated_fuel_constant": round(tw.k, 1) if valid else None, "prior_fuel_constant": Twin.K_PRIOR,
                                 "true_fuel_constant": 2400.0, "calibrated_egt_offset": round(tw.egt_off, 2) if valid else None,
                                 "windows_used": tw.used, "windows_without_judgement": tw.skipped,
                                 "first_alarm_s": tw.alarm_at, "alarm_intervals_s": tw.alarms,
                                 "false_alarm": tw.alarm_at is not None and tw.alarm_at < deg_start,
                                 "detection_delay_s": None if tw.alarm_at is None or tw.alarm_at < deg_start
                                 else round(tw.alarm_at - deg_start, 2)}
    result["series"] = series
    with open(args.output, "w") as fh:
        json.dump(result, fh, indent=1, default=lambda x: round(x, 5) if isinstance(x, float) else x)
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("autopilot")
    a.add_argument("run_dir")
    a.add_argument("--arbiter", required=True)
    a.add_argument("--arbiter-config", required=True)
    a.add_argument("-o", "--output", required=True)
    a.add_argument("--mode", choices=("host", "qnx"), default="host")
    t = sub.add_parser("twin")
    t.add_argument("run_dir")
    t.add_argument("-o", "--output", required=True)
    t.add_argument("--mode", choices=("host", "qnx"), default="host")
    args = ap.parse_args()
    try:
        res = run_autopilot(args) if args.cmd == "autopilot" else run_twin(args)
    except ar.StrictError as exc:
        print(f"avionics_sim: REJECTED: {exc}", file=sys.stderr)
        return 2
    summary = {k: v for k, v in res.items() if k != "series"}
    if args.cmd == "autopilot":
        for v in summary["configs"].values():
            for k in ("timeline", "episodes", "arbiter_summary"):
                v.pop(k, None)
    print(json.dumps(summary, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
