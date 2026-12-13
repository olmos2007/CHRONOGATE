#!/usr/bin/env python3
"""ROS 2 / MCAP import of two topics, and a comparison with header-only pairing (ApproximateTime style).

    mcap_import.py synth OUT.mcap [--seed N]                         SYNTHETIC recording (for tests/demos)
    mcap_import.py import IN.mcap -o DIR --ref TOPIC:RATE:UNC --member TOPIC:RATE:UNC:TOL --max-skew D
                   [--declared-loss TOPIC:N ...]
    mcap_import.py compare RUN_DIR DIR/import.json --max-interval D [--mode host]

import keeps, for every message, its header stamp (the time the driver claims), the recorder's log
time, the publish time, the topic and the declared clock source and uncertainty, in DIR/import.json
(with the SHA-256 of the MCAP file). It writes DIR/config.conf and DIR/scenario.csv for cg_host_sim:
capture = header stamp, send = log time, uncertainty = the declared per-topic uncertainty. Only messages
whose payload starts with a std_msgs/Header (CDR, little or big endian) are read; anything else is
refused, never guessed. ROS 2 headers carry no sequence: the sequence is the topic's log order.
Losses the recorder reports only as totals (rosbag2 statistics) are passed with --declared-loss and kept
as aggregate losses of the topic: they are not assigned to any frame, because which frames were lost is
unknown.

compare pairs the two topics by header stamps alone, as ROS message_filters ApproximateTime does
(each message used at most once, ordered, pairs within max_interval; this is a simplified
re-implementation for two topics, not the ROS code), and puts each pair next to the CHRONOGATE window of
the same reference message: AGREE (paired and PASS), DISAGREE (paired but proven FAIL, or not paired
but PASS) or CLOCK_UNKNOWN (paired by headers, INDETERMINATE for CHRONOGATE because the declared clock
uncertainty does not allow a decision) or REFERENCE_REJECTED (paired by headers, but the monitor refused
the reference message itself, e.g. FUTURE_TIMESTAMP: its stamp lies after its own arrival). Durations: 5ms, 100us, 1s, 30ns."""
import argparse
import csv
import hashlib
import json
import math
import os
import re
import struct
import subprocess
import sys

UNIT = {"ns": 1, "us": 1_000, "ms": 1_000_000, "s": 1_000_000_000}


def dur(text):
    m = re.fullmatch(r"\s*(\d+(?:\.\d+)?)\s*(ns|us|ms|s)\s*", text)
    if not m:
        raise argparse.ArgumentTypeError(f"bad duration {text!r}")
    return int(round(float(m.group(1)) * UNIT[m.group(2)]))


HEADER_SCHEMA = b"builtin_interfaces/Time stamp\nstring frame_id\n"


def cdr_header(data):
    """(sec, nanosec, frame_id) from a CDR-encoded message that starts with std_msgs/Header."""
    if len(data) < 16 or data[0] != 0 or data[1] not in (0, 1):
        raise ValueError("not a CDR payload")
    end = "<" if data[1] == 1 else ">"
    sec, nsec, n = struct.unpack_from(end + "iII", data, 4)
    if not (0 <= nsec < 1_000_000_000) or 16 + n > len(data) or n == 0 or data[16 + n - 1] != 0:
        raise ValueError("payload does not start with std_msgs/Header")
    return sec, nsec, data[16:16 + n - 1].decode("utf-8", "strict")


def encode_header(sec, nsec, frame):
    f = frame.encode() + b"\0"
    return b"\x00\x01\x00\x00" + struct.pack("<iII", sec, nsec, len(f)) + f


def synth(path, seed=1):
    """SYNTHETIC recording: /imu at 200 Hz (header 0.1 ms after capture), /camera at 30 Hz whose driver
    stamps up to 8 ms away from the real exposure (declared uncertainty 8 ms), log time = capture +
    transport latency; three camera messages are missing and reported only as a total."""
    from mcap.writer import Writer
    import random
    rng = random.Random(seed)
    t0 = 1_700_000_000 * 10 ** 9
    with open(path, "wb") as f:
        w = Writer(f)
        w.start(profile="ros2", library="chronogate synthetic")
        sid = w.register_schema(name="std_msgs/msg/Header", encoding="ros2msg", data=HEADER_SCHEMA)
        ch = {t: w.register_channel(topic=t, message_encoding="cdr", schema_id=sid,
                                    metadata={"synthetic": "true"}) for t in ("/imu", "/camera")}
        msgs = []
        for k in range(int(10 * 200)):
            cap = t0 + k * 5_000_000
            msgs.append(("/imu", cap + 100_000, cap + rng.randint(300_000, 900_000), "imu"))
        lost = {40, 41, 150}
        for k in range(int(10 * 30)):
            if k in lost:
                continue
            cap = t0 + 1_000_000 + k * 33_333_333
            stamp = cap + rng.randint(-8_000_000, 8_000_000)
            msgs.append(("/camera", stamp, cap + rng.randint(4_000_000, 9_000_000), "camera"))
        msgs.sort(key=lambda m: m[2])
        for seq, (topic, stamp, log, frame) in enumerate(msgs):
            w.add_message(channel_id=ch[topic], log_time=log, publish_time=log, sequence=seq,
                          data=encode_header(stamp // 10 ** 9, stamp % 10 ** 9, frame))
        w.finish()


def read(path, topics):
    from mcap.reader import make_reader
    out = {t: [] for t in topics}
    with open(path, "rb") as f:
        r = make_reader(f)
        for schema, channel, msg in r.iter_messages(topics=list(topics)):
            if channel.message_encoding != "cdr":
                raise ValueError(f"{channel.topic}: encoding {channel.message_encoding}, only cdr is read")
            sec, nsec, frame = cdr_header(msg.data)
            out[channel.topic].append({"stamp_ns": sec * 10 ** 9 + nsec, "log_ns": msg.log_time,
                                       "publish_ns": msg.publish_time, "frame_id": frame,
                                       "schema": schema.name if schema else None})
    return out


def do_import(a):
    ref_t, ref_rate, ref_unc = a.ref.split(":")
    mem_t, mem_rate, mem_unc, mem_tol = a.member.split(":")
    msgs = read(a.mcap, (ref_t, mem_t))
    for t in (ref_t, mem_t):
        if not msgs[t]:
            raise SystemExit(f"mcap_import: no message on {t}")
        msgs[t].sort(key=lambda m: m["log_ns"])
    sha = hashlib.sha256(open(a.mcap, "rb").read()).hexdigest()
    t0 = min(m["stamp_ns"] for t in msgs for m in msgs[t]) - 1_000_000
    tsend0 = min(m["log_ns"] for t in msgs for m in msgs[t])
    t0 = min(t0, tsend0)
    span = max(m["log_ns"] for t in msgs for m in msgs[t]) - t0
    os.makedirs(a.out, exist_ok=True)
    rows = []
    src = {ref_t: (2, dur(ref_unc)), mem_t: (1, dur(mem_unc))}
    for t in (ref_t, mem_t):
        for seq, m in enumerate(msgs[t]):
            m["sequence"] = seq
            rows.append([m["log_ns"] - t0, src[t][0], 1, seq, m["stamp_ns"] - t0, src[t][1], "", 0])
    rows.sort(key=lambda r: (r[0], r[1], r[3]))
    with open(os.path.join(a.out, "scenario.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["send_offset_ns", "source_id", "boot_id", "sequence", "capture_offset_ns", "uncertainty_ns", "fault", "fault_id"])
        w.writerows(rows)
    name = lambda t: re.sub(r"[^A-Za-z0-9]", "_", t.strip("/")).upper()[:15] or "TOPIC"  # noqa: E731
    max_unc = max(dur(ref_unc), dur(mem_unc))
    conf = f"""# Generated by tools/mcap_import.py from {os.path.basename(a.mcap)} (sha256 {sha})
# Both topics are stamped by clocks declared to be the recorder's clock (domain 1); per-message
# uncertainty is the declared per-topic value. ROS 2 headers carry no sequence: log order is used.
[monitor]
config_schema = 1
service_name = chronogate
tick = 10ms
overflow_policy = backpressure
max_mapping_uncertainty = {max(max_unc // 1000 + 1, 1000)}us
[scenario]
duration = {math.ceil(span / 1e9) + 1}s
seed = 1
[domain 1]
kind = monotonic
[source 1]
name = {name(mem_t)}
domain = 1
rate_hz = {mem_rate}
sequence_bits = 32
max_age = 200ms
max_lateness = 100ms
retention = 1s
silence_timeout = 500ms
[source 2]
name = {name(ref_t)}
domain = 1
rate_hz = {ref_rate}
sequence_bits = 32
max_age = 200ms
max_lateness = 100ms
retention = 1s
silence_timeout = 500ms
[group 1]
reference = 2
members = 1@{dur(mem_tol)}ns
max_skew = {a.max_skew}ns
timeout = 300ms
"""
    with open(os.path.join(a.out, "config.conf"), "w") as f:
        f.write(conf)
    losses = {}
    for spec in a.declared_loss or []:
        t, n = spec.rsplit(":", 1)
        losses[t] = {"count": int(n), "attributed_to_frames": False,
                     "note": "recorder statistic (total only); which frames were lost is unknown"}
    meta = {"schema": "chronogate.mcap_import/1", "mcap": os.path.basename(a.mcap), "mcap_sha256": sha,
            "t0_ns": t0, "topics": {ref_t: {"role": "reference", "source_id": 2, "uncertainty_ns": dur(ref_unc)},
                                    mem_t: {"role": "member", "source_id": 1, "uncertainty_ns": dur(mem_unc),
                                            "tolerance_ns": dur(mem_tol)}},
            "clock_source": "declared: recorder clock (domain 1)", "aggregate_losses": losses,
            "max_skew_ns": a.max_skew, "messages": {t: msgs[t] for t in msgs}}
    with open(os.path.join(a.out, "import.json"), "w") as f:
        json.dump(meta, f)
    print(os.path.join(a.out, "config.conf"))


def approximate_pairs(ref, mem, max_interval):
    """Two-topic header pairing: for each reference message in order, the unused member message with the
    nearest header stamp after the previous pair, if within max_interval."""
    pairs, j = {}, 0
    mem = sorted(mem, key=lambda m: m["stamp_ns"])
    for r in sorted(ref, key=lambda m: m["stamp_ns"]):
        while j + 1 < len(mem) and abs(mem[j + 1]["stamp_ns"] - r["stamp_ns"]) <= abs(mem[j]["stamp_ns"] - r["stamp_ns"]):
            j += 1
        if j < len(mem) and abs(mem[j]["stamp_ns"] - r["stamp_ns"]) <= max_interval:
            pairs[r["sequence"]] = (mem[j]["sequence"], abs(mem[j]["stamp_ns"] - r["stamp_ns"]))
            j += 1
    return pairs


def do_compare(a):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import analyze_run as ar
    import window_card
    meta = json.load(open(a.import_json))
    run = ar.load_run(a.run_dir, a.mode)
    ref_t = next(t for t, v in meta["topics"].items() if v["role"] == "reference")
    mem_t = next(t for t, v in meta["topics"].items() if v["role"] == "member")
    pairs = approximate_pairs(meta["messages"][ref_t], meta["messages"][mem_t], a.max_interval)
    cards = {c["reference"]["sequence"]: c for c in window_card.build(run)}
    ref_sid = meta["topics"][ref_t]["source_id"]
    rejected = {}
    for e in run["events"]:
        if e["source_id"] == ref_sid and e["window_id"] is None and e["event_type"] not in ar.NOT_ANOMALY:
            rejected.setdefault(e["sequence"], e["event_type"])
    rows, tally = [], {}
    for seq in sorted(set(pairs) | set(cards)):
        c, p = cards.get(seq), pairs.get(seq)
        v = c["verdict"] if c else "NO_WINDOW"
        if c is None and p and seq in rejected:
            cls = "REFERENCE_REJECTED"      # e.g. FUTURE_TIMESTAMP: the stamp claims a time after arrival
            v = rejected[seq]
        elif p and v == "INDETERMINATE":
            cls = "CLOCK_UNKNOWN" if c["status"] == "SKEW_UNCERTAIN" else "EVIDENCE_INCOMPLETE"
        elif (p is not None) == (v == "PASS"):
            cls = "AGREE"
        elif p is None and v in ("FAIL", "INDETERMINATE", "NO_WINDOW"):
            cls = "AGREE"
        else:
            cls = "DISAGREE"
        tally[cls] = tally.get(cls, 0) + 1
        rows.append({"reference_sequence": seq, "header_pair": p, "verdict": v,
                     "status": c["status"] if c else None, "lower_ns": c["lower_ns"] if c else None,
                     "upper_ns": c["upper_ns"] if c else None, "class": cls})
    example = next((r for r in rows if r["class"] == "CLOCK_UNKNOWN"), None)
    out = {"schema": "chronogate.mcap_compare/1", "receipt_sha256": run["receipt"]["sha256"],
           "max_interval_ns": a.max_interval, "header_pairs": len(pairs), "windows": len(cards), "classes": tally,
           "aggregate_losses": meta["aggregate_losses"], "example_clock_unknown": example, "rows": rows}
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1)
    print(f"header pairs {len(pairs)}, windows {len(cards)}: " + ", ".join(f"{k} {v}" for k, v in sorted(tally.items())))
    if example:
        print(f"  example: reference #{example['reference_sequence']} paired by headers "
              f"(|Δ| {example['header_pair'][1] / 1e6:.3f} ms) but CHRONOGATE bounds the true skew only to "
              f"[{example['lower_ns'] / 1e6:.3f}, {example['upper_ns'] / 1e6:.3f}] ms against max_skew "
              f"{meta['max_skew_ns'] / 1e6:g} ms: INDETERMINATE")
    for t, l in meta["aggregate_losses"].items():
        print(f"  {t}: {l['count']} messages lost per the recorder, not attributed to frames")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("synth")
    s.add_argument("out")
    s.add_argument("--seed", type=int, default=1)
    i = sub.add_parser("import")
    i.add_argument("mcap")
    i.add_argument("-o", "--out", required=True)
    i.add_argument("--ref", required=True)
    i.add_argument("--member", required=True)
    i.add_argument("--max-skew", type=dur, required=True)
    i.add_argument("--declared-loss", action="append")
    c = sub.add_parser("compare")
    c.add_argument("run_dir")
    c.add_argument("import_json")
    c.add_argument("--max-interval", type=dur, required=True)
    c.add_argument("--mode", default="host", choices=("host", "qnx"))
    c.add_argument("--json")
    a = ap.parse_args()
    if a.cmd == "synth":
        synth(a.out, a.seed)
        print(a.out)
        return 0
    return do_import(a) or 0 if a.cmd == "import" else do_compare(a)


if __name__ == "__main__":
    sys.exit(main())
