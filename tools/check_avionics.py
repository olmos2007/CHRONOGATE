#!/usr/bin/env python3
"""Checks the avionics demonstrations against the results stated before the runs (docs/avionics.md).

    check_avionics.py --autopilot AUTOPILOT.json --twin TWIN.json [--strict-counts]

Required on every platform (they follow from the rules, not from exact timing):
  autopilot  with verdicts: no time above 12 deg angle of attack nor above 2.5 g; every frame in which the
             arbiter used a lane had a PASS verdict on that lane; reconfiguration to lane B within 100 ms of
             the first lost ADC_1 sample; fallback within 100 ms of the first ADC_2 clock fault sample; lane A
             again within 1 s of ADC_1's return; no protocol error.
             without evidence: some time above the 15 deg stall angle (the stale-value hazard is real in
             this scenario); without arbiter: above 2.5 g and above 15 deg during episode E1.
  twin       latest-value twin alarms before the degradation (false alarm); the gated twin does not, and
             alarms within 10 s after it began; the gated twin used exactly the PASS windows.
--strict-counts also requires the host reference verdict counts per lane (virtual time; on QNX the real
arrival times may move a window across a timeout, so there they are reported, not required).
Exit 0 = as expected, 1 = differs."""
import argparse
import json
import sys

HOST_COUNTS = {"lane_A": {"PASS": 999, "INDETERMINATE": 501}, "lane_B": {"PASS": 1450, "FAIL": 49, "INDETERMINATE": 1},
               "twin": {"PASS": 1040, "INDETERMINATE": 160}}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--autopilot", required=True)
    ap.add_argument("--twin", required=True)
    ap.add_argument("--strict-counts", action="store_true")
    ap.add_argument("--lane-counts", help="JSON file with the per-lane verdict counts of the autopilot run")
    a = ap.parse_args()
    auto, twin = json.load(open(a.autopilot)), json.load(open(a.twin))
    problems = []

    def need(cond, what):
        print(("  ok      " if cond else "  DIFFERS ") + what)
        if not cond:
            problems.append(what)

    g, h, n = (auto["configs"][k] for k in ("gated", "hold_last", "none"))
    rc = auto["reconfiguration"]
    print("autopilot:")
    need(g["metrics"]["alpha_above_prot_s"] == 0, f"with verdicts: 0 s above 12 deg (max {g['metrics']['alpha_max_deg']} deg)")
    need(g["metrics"]["nz_above_limit_s"] == 0, f"with verdicts: 0 s above 2.5 g (max {g['metrics']['nz_max_g']} g)")
    untrusted = [f["t"] for f in auto["series"]["gated"]
                 if (f["lane"] == 0 and f["verdict_A"] != "PASS") or (f["lane"] == 1 and f["verdict_B"] != "PASS")]
    need(not untrusted, f"with verdicts: a lane was used only with a PASS verdict ({len(untrusted)} frames otherwise)")
    need(rc["switch_latency_ms"] is not None and rc["switch_latency_ms"] <= 100,
         f"lane B within 100 ms of the ADC_1 loss ({rc['switch_latency_ms']} ms)")
    need(rc["no_trusted_lane_latency_ms"] is not None and rc["no_trusted_lane_latency_ms"] <= 100,
         f"fallback within 100 ms of the ADC_2 clock fault ({rc['no_trusted_lane_latency_ms']} ms)")
    need(rc["normal_again_after_adc1_back_ms"] is not None and rc["normal_again_after_adc1_back_ms"] <= 1000,
         f"lane A again within 1 s of ADC_1's return ({rc['normal_again_after_adc1_back_ms']} ms)")
    for k in ("gated", "hold_last"):
        need(auto["configs"][k]["arbiter_summary"]["protocol_errors"] == 0, f"{k}: no protocol error")
    need(h["metrics"]["alpha_above_stall_s"] > 0,
         f"without evidence: above 15 deg for {h['metrics']['alpha_above_stall_s']} s (max {h['metrics']['alpha_max_deg']} deg)")
    e1 = next(e for e in auto["episodes"] if e["episode"].startswith("E1"))
    need(n["metrics"]["nz_first_above_limit_s"] is not None and e1["start_s"] <= n["metrics"]["nz_first_above_limit_s"] <= e1["end_s"]
         and n["metrics"]["alpha_first_above_stall_s"] is not None
         and e1["start_s"] <= n["metrics"]["alpha_first_above_stall_s"] <= e1["end_s"],
         f"without arbiter: above 2.5 g at {n['metrics']['nz_first_above_limit_s']} s and above 15 deg at "
         f"{n['metrics']['alpha_first_above_stall_s']} s, during E1")
    lanes = {"lane_A": {}, "lane_B": {}}
    if a.lane_counts:
        lanes = json.load(open(a.lane_counts))
    print("twin:")
    tl, tg = twin["twins"]["latest"], twin["twins"]["gated"]
    if "calibration" in tg:
        need(tg["calibration"]["state"] == "validated", "gated calibration accepted")
        need(tg["both_channels_s"] is not None and twin["degradation_starts_s"] <= tg["both_channels_s"] <= 55,
             "dual-channel evidence after the injected onset")
        need(all(start >= twin["degradation_starts_s"] for start, _ in tg["alarm_intervals_s"]),
             "no pre-onset gated alarm interval")
    need(tl["false_alarm"], f"latest-value twin alarms before the degradation (first alarm {tl['first_alarm_s']} s)")
    need(not tg["false_alarm"] and tg["detection_delay_s"] is not None and tg["detection_delay_s"] <= 10.0,
         f"gated twin: no false alarm, detection {tg['detection_delay_s']} s after the degradation began")
    used_non_pass = [r["t"] for r in twin["series"] if r["gated"] is not None and r["verdict"] != "PASS"]
    need(not used_non_pass and tg["windows_without_judgement"] == sum(v for k, v in twin["verdicts"].items() if k != "PASS"),
         f"gated twin used exactly the PASS windows ({tg['windows_used']} used, {tg['windows_without_judgement']} without judgement)")
    counts = dict(lanes, twin=twin["verdicts"])
    for k, ref in HOST_COUNTS.items():
        have = counts.get(k) or {}
        line = f"{k} verdicts {have} (host reference {ref})"
        if a.strict_counts:
            need(have == ref, line)
        else:
            print("  info    " + line)
    print("avionics: " + ("AS EXPECTED" if not problems else "DIFFERS"))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
