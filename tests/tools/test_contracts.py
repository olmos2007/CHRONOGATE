#!/usr/bin/env python3
"""V3.3 stage D2: temporal contracts, three evaluators that must agree.

    test_contracts.py SIM RUNCHECK WORK [CASES]

Fixed in advance:
  1. random small traces x random formulas: the offline interval algebra, the online transducers
     and a per-nanosecond brute-force definition give the same signal value at T0 (the verdict),
     and the offline signal equals brute force at every instant;
  2. online prefixes: every verdict decided on a prefix (open world) is the final verdict, the
     only other prefix answer is UNKNOWN (no decision is ever revised);
  3. a quota smaller than the buffers a contract needs ends RESOURCE_LIMIT, never PASS or FAIL;
  4. on real sealed runs (demo, normal) offline == online for a fixed contract set, with the
     expected verdicts, and the CLI binds the run's receipt digest; a broken contract file is refused.
"""
import json
import os
import random
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
CASES = int(sys.argv[4]) if len(sys.argv) > 4 else 3000
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import cg_contracts as cc  # noqa: E402

F, U, T = cc.F, cc.U, cc.T
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail)[:3000])


# ---------------------------------------------------------------- brute force (definition)

def brute(node, tr, t, t1, closed, memo):
    key = (id(node), t)
    if key in memo:
        return memo[key]
    kind = node[0]
    if kind == "const":
        v = node[1]
    elif kind == "not":
        v = 2 - brute(node[1], tr, t, t1, closed, memo)
    elif kind in ("and", "or"):
        vs = [brute(node[1], tr, t, t1, closed, memo), brute(node[2], tr, t, t1, closed, memo)]
        v = min(vs) if kind == "and" else max(vs)
    elif kind == "kofn":
        vs = [brute(o, tr, t, t1, closed, memo) for o in node[2]]
        v = T if sum(x == T for x in vs) >= node[1] else (F if sum(x != F for x in vs) < node[1] else U)
    elif kind in ("eventually", "always"):
        a, b, sub = node[1], node[2], node[3]
        vals = []
        hi = t + b if b is not None else t1 - 1
        for x in range(t + a, min(hi, t1 - 1) + 1):
            vals.append(brute(sub, tr, x, t1, closed, memo))
        if (b is not None and hi >= t1) or (b is None and not closed):
            vals.append(U)
        if kind == "eventually":
            v = max(vals) if vals else F
        else:
            v = min(vals) if vals else T
    elif kind == "event":
        v = T if any(e[0] == t and e[1] == node[1] and (node[2] is None or e[2] == node[2]) for e in tr["events"]) else F
    elif kind in ("closed", "pass", "complete"):
        here = [c for c in tr["closes"] if c[0] == t and c[1] == node[1]]
        if kind == "closed":
            v = T if here else F
        elif kind == "pass":
            v = min([{"PASS": T, "FAIL": F}.get(c[2], U) for c in here], default=T)
        else:
            v = min([{"COMPLETE": T, "PARTIAL": F}.get(c[3], U) for c in here], default=T)
    else:
        acc = [e for e in tr["events"] if e[1] == "ACCEPT" and e[2] == node[1] and e[0] <= t]
        if node[0] == "gap":
            v = T if acc and t - max(e[0] for e in acc) <= node[2] else F
        else:
            best, pending = None, False
            for e in acc:
                if e[3]:
                    best = e[0] - e[4] if best is None else max(best, e[0] - e[4])
                    pending = False
                else:
                    pending = True
            v = T if best is not None and t <= best + node[2] else (U if pending else F)
    memo[key] = v
    return v


def signal_at(sig, t):
    for s, e, v in sig:
        if s <= t < e:
            return v
    raise AssertionError(f"signal does not cover {t}: {sig}")


# ---------------------------------------------------------------- random cases

def rand_trace(rng):
    n = rng.randint(0, 9)
    events = []
    for _ in range(n):
        t = rng.randint(0, 24)
        typ = rng.choice(["ACCEPT", "ACCEPT", "ACCEPT", "GAP_CONFIRMED", "SOURCE_RECOVERED"])
        mapped = rng.random() < 0.8
        events.append((t, typ, rng.choice([1, 2]), 1 if mapped else 0, rng.randint(0, 4) if mapped else 0))
    closes = [(rng.randint(0, 24), 1, rng.choice(["PASS", "FAIL", "INDETERMINATE"]),
               rng.choice(["COMPLETE", "PARTIAL", "UNKNOWN"])) for _ in range(rng.randint(0, 4))]
    events.sort(key=lambda e: e[0])
    closes.sort(key=lambda c: c[0])
    times = [e[0] for e in events] + [c[0] for c in closes] + [0]
    return {"events": events, "closes": closes, "t0": min(times), "t1": max(times) + 1 + rng.randint(0, 3)}


def rand_formula(rng, depth):
    if depth == 0 or rng.random() < 0.3:
        kind = rng.choice(["event", "fresh", "gap", "closed", "pass", "complete", "const"])
        if kind == "event":
            return ("event", rng.choice(["ACCEPT", "GAP_CONFIRMED", "SOURCE_RECOVERED"]), rng.choice([None, 1, 2]))
        if kind in ("fresh", "gap"):
            return (kind, rng.choice([1, 2]), rng.randint(0, 6))
        if kind == "const":
            return ("const", rng.choice([T, F]))
        return (kind, 1)
    kind = rng.choice(["not", "and", "or", "eventually", "always", "kofn", "eventually", "always"])
    if kind == "not":
        return ("not", rand_formula(rng, depth - 1))
    if kind in ("and", "or"):
        return (kind, rand_formula(rng, depth - 1), rand_formula(rng, depth - 1))
    if kind == "kofn":
        ops = tuple(rand_formula(rng, depth - 1) for _ in range(rng.randint(1, 3)))
        return ("kofn", rng.randint(0, len(ops)), ops)
    a = rng.randint(0, 3)
    b = None if rng.random() < 0.3 else a + rng.randint(0, 6)
    return (kind, a, b, rand_formula(rng, depth - 1))


def stream_verdict(node, tr, prefix=None, quota=None):
    st = cc.Stream(node, tr["t0"], quota)
    for o in cc.observations(tr):
        if prefix is not None and o[1] >= prefix:
            break
        st.feed(o)
    return st.finish(prefix if prefix is not None else tr["t1"], closed=prefix is None)


rng = random.Random(20261213)
mismatch, prefix_bad, decided_early, by_value = [], [], 0, {T: 0, F: 0, U: 0}
for case in range(CASES):
    tr = rand_trace(rng)
    node = rand_formula(rng, rng.randint(1, 4))
    t0, t1 = tr["t0"], tr["t1"]
    sig = cc.offline_sig(node, tr, t0, t1, closed=True)
    memo = {}
    for t in range(t0, t1):
        if signal_at(sig, t) != brute(node, tr, t, t1, True, memo):
            mismatch.append(("offline!=brute", case, t, node, tr))
            break
    final = sig[0][2]
    by_value[final] += 1
    try:
        online = stream_verdict(node, tr)
    except Exception as exc:  # noqa: BLE001 - a crash is a finding
        mismatch.append(("stream crashed", case, repr(exc), node, tr))
        continue
    if online != final:
        mismatch.append(("stream!=offline", case, online, final, node, tr))
    for p in range(t0 + 1, t1):
        pv = stream_verdict(node, tr, prefix=p)
        po = cc.offline_sig(node, tr, t0, p, closed=False)[0][2]
        pb = brute(node, tr, t0, p, False, {})
        if not (pv == po == pb):
            prefix_bad.append(("prefix evaluators differ", case, p, pv, po, pb, node, tr))
            break
        if pv != U and pv != final:
            prefix_bad.append(("prefix decision revised", case, p, pv, final, node, tr))
            break
        if pv != U:
            decided_early += 1
            break
expect(not mismatch, f"{CASES} random cases: offline == brute force at every instant, online == offline",
       mismatch[:2])
expect(not prefix_bad, "online prefixes: three evaluators agree, a decided verdict is never revised", prefix_bad[:2])
expect(min(by_value.values()) > CASES // 50, f"verdicts spread over PASS/FAIL/UNKNOWN {by_value}")
expect(decided_early > CASES // 10, f"{decided_early} verdicts decided before the end of the trace")

# Quota: a window of 1 s over a dense signal needs many segments
tr = {"events": [(t * 10, "ACCEPT", 1, 1, 0) for t in range(200)], "closes": [], "t0": 0, "t1": 2000}
node = ("always", 0, None, ("or", ("not", ("event", "ACCEPT", 1)), ("eventually", 1, 1000, ("event", "ACCEPT", 1))))
expect(stream_verdict(node, tr) == cc.offline_sig(node, tr, 0, 2000, True)[0][2], "dense case: online == offline")
res = cc.evaluate_stream([("dense", node)], tr, quota=8)
expect(res[0]["verdict"] == "RESOURCE_LIMIT", "quota exceeded -> RESOURCE_LIMIT, not PASS or FAIL", res)
res = cc.evaluate_stream([("dense", node)], tr, quota=1000)
# the last response window reaches past the end of the trace: UNKNOWN is the exact answer here
expect(res[0]["verdict"] == cc.NAMES[cc.offline_sig(node, tr, 0, 2000, True)[0][2]] == "UNKNOWN"
       and res[0]["peak_buffered"] <= 1000, "enough quota -> the exact verdict (offline's)", res)
tr["t1"] = 3000
expect(cc.evaluate_stream([("dense", node)], tr, quota=1000)[0]["verdict"] == "FAIL",
       "the same trace observed 1 s longer without an ACCEPT -> FAIL")

# Real sealed runs
CONTRACTS = """
contract imu_fresh:    always[1s, inf] fresh(IMU) <= 30ms
contract gps_gap:      always[1s, inf] gap(GPS) <= 250ms
contract recover:      response(event(GAP_CONFIRMED), event(SOURCE_RECOVERED), 2s)
contract aligned:      always pass(1)
contract evidence:     completeness(1) >= 0.95
contract two_of_three: always[1s, inf] kofn(2, gap(IMU) <= 20ms, gap(RADAR) <= 60ms, gap(GPS) <= 120ms)
contract cam_fresh:    always[1s, inf] fresh(CAMERA) <= 100ms
"""
EXPECTED = {
    "demo": {"aligned": "FAIL", "evidence": "PASS", "cam_fresh": "UNKNOWN"},
    "normal": {"imu_fresh": "PASS", "gps_gap": "PASS", "recover": "PASS", "aligned": "PASS", "evidence": "PASS",
               "two_of_three": "PASS"},
}
os.makedirs(WORK, exist_ok=True)
cfile = os.path.join(WORK, "contracts.txt")
with open(cfile, "w") as fh:
    fh.write(CONTRACTS)
tool = os.path.join(ROOT, "tools", "cg_contracts.py")
for name in ("demo", "normal"):
    run = os.path.join(WORK, name)
    if os.path.exists(run):
        subprocess.run(["rm", "-rf", run])
    p = subprocess.run([SIM, "-c", os.path.join(ROOT, "config", f"{name}.conf"), "-o", run, "-r", f"c_{name}"],
                       capture_output=True, text=True)
    p = subprocess.run([CHECK, run, "--host"], capture_output=True, text=True)
    expect(p.returncode == 0, f"{name}: sealed", p.stderr)
    out = {}
    for mode in ("offline", "stream"):
        j = os.path.join(WORK, f"{name}_{mode}.json")
        args = [sys.executable, tool, run, "--mode", "host", cfile, "--json", j] + (["--stream"] if mode == "stream" else [])
        p = subprocess.run(args, capture_output=True, text=True)
        out[mode] = json.load(open(j))
        expect(p.returncode in (0, 1, 3), f"{name} {mode}: evaluated", p.stderr)
    off = {c["name"]: c["verdict"] for c in out["offline"]["contracts"]}
    onl = {c["name"]: c["verdict"] for c in out["stream"]["contracts"]}
    expect(off == onl, f"{name}: online == offline on every contract {off}", onl)
    expect(all(off[k] == v for k, v in EXPECTED[name].items()), f"{name}: expected verdicts {EXPECTED[name]}", off)
    expect(len(out["offline"]["receipt_sha256"]) == 64, f"{name}: report bound to the run receipt")
with open(os.path.join(WORK, "bad.txt"), "w") as fh:
    fh.write("contract x: always fresh(NOPE) <= 1ms\n")
p = subprocess.run([sys.executable, tool, os.path.join(WORK, "demo"), "--mode", "host", os.path.join(WORK, "bad.txt")],
                   capture_output=True, text=True)
expect(p.returncode == 2 and "unknown source" in p.stderr, "unknown source refused", p.stderr)

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
