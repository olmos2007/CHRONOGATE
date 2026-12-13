#!/usr/bin/env python3
"""V3.3 stage E: failure propagation graph, diagnosis, structure and restoration.

    test_tfpg.py SIM RUNCHECK WORK [CASES]

Fixed in advance ("no contradictory conclusions; comparison with exhaustive search and greedy"):
  1. one k-of-n rule: on random graphs, the failure cone (P, thresholds) equals the nodes the
     availability what-if (G, kofn) marks unavailable, for every set of up to 3 failed roots;
  2. diagnosis: on random small graphs and observations, the SMT model equals a brute force over
     every onset and integer edge delay; the interval relaxation never calls a satisfiable case
     CONTRADICTED, and is exact when no two observed nodes share a delay variable (depth one);
  3. cut sets are failing, minimal and complete up to order 3; on pure-redundancy graphs (every
     gate needs one input) a root is a single-element cut set iff it dominates the consumer;
     lambda_2 is 0 exactly for disconnected graphs;
  4. restoration: the MILP (HiGHS) value equals exhaustive search on every instance, its own
     claim equals the independent k-of-n recomputation, the discrete-event simulation ends at
     the plan's value, greedy never beats it and loses on some instances (k-of-n needs two repairs);
  5. on the demo run, the Intelligence report carries the graph, hypotheses, cut sets, dominators,
     lambda_2 and a checked restoration plan.
"""
import itertools
import json
import os
import random
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
CASES = int(sys.argv[4]) if len(sys.argv) > 4 else 400
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import cg_tfpg as tf  # noqa: E402
from cg_logic import F, T  # noqa: E402

failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail)[:3000])


def rand_graph(rng, maxdelay=3, single_input=False, redundancy=False):
    g = tf.Graph()
    ns = rng.randint(2, 4)
    srcs = [f"source:{i}" for i in range(1, ns + 1)]
    for s in srcs:
        g.add(s, "source", root=True)
    if rng.random() < 0.5 and not single_input:
        g.add("cause:c", "cause", root=True)
        for s in rng.sample(srcs, rng.randint(1, ns)):
            g.connect("cause:c", s, (rng.randint(0, maxdelay), rng.randint(0, maxdelay)) if False else sorted((rng.randint(0, maxdelay), rng.randint(0, maxdelay))))
    pool = list(srcs)
    for i in range(rng.randint(1, 2)):
        nid = f"group:{i + 1}"
        g.add(nid, "group")
        ins = rng.sample(srcs if single_input else pool, 1 if single_input else rng.randint(1, min(3, len(pool))))
        for x in ins:
            g.connect(x, nid, tuple(sorted((rng.randint(0, maxdelay), rng.randint(0, maxdelay)))))
        g.nodes[nid]["min"] = 1 if redundancy else rng.randint(1, len(ins))
        pool.append(nid)
    for i in range(rng.randint(1, 2)):
        nid = f"consumer:c{i}"
        g.add(nid, "consumer")
        ins = rng.sample(pool, 1 if single_input else rng.randint(1, min(3, len(pool))))
        for x in ins:
            g.connect(x, nid, tuple(sorted((rng.randint(0, maxdelay), rng.randint(0, maxdelay)))))
        g.nodes[nid]["min"] = 1 if redundancy else rng.randint(1, len(ins))
        pool.append(nid)
    for n, v in g.nodes.items():
        if v["kind"] == "source" and v["inputs"]:
            v["min"] = 1 if redundancy else len(v["inputs"])
    return g.finish()


# 1. G == P
rng = random.Random(20261213)
bad = []
for case in range(CASES):
    g = rand_graph(rng)
    for size in range(0, 4):
        for combo in itertools.combinations(g.roots, size):
            cone = tf.failure_cone(g, set(combo))
            val = tf.availability(g, set(combo))
            if cone != {n for n, v in val.items() if v == F}:
                bad.append((case, combo, sorted(cone)))
expect(not bad, f"{CASES} random graphs: failure cone (thresholds) == unavailable nodes (kofn) for every root set up to 3", bad[:2])


# 2. diagnosis: SMT == brute force, interval sound (exact on single-input graphs)
def brute_feasible(g, root, obs, t0, t1, L):
    cone = tf.failure_cone(g, {root})
    edges = [(i, n) for n in g.order if n in cone and n != root for i in g.nodes[n]["inputs"] if i in cone]
    ranges = [range(g.nodes[n]["delay"][i][0], g.nodes[n]["delay"][i][1] + 1) for i, n in edges]
    for tau in range(t0 - L, t1 + 1):
        for ds in itertools.product(*ranges):
            d = dict(zip(edges, ds))
            act = {root: tau}
            for n in g.order:
                if n not in cone or n == root:
                    continue
                k = len(g.nodes[n]["inputs"]) - g.nodes[n]["min"] + 1
                arr = sorted(act[i] + d[(i, n)] for i in g.nodes[n]["inputs"] if i in cone)
                act[n] = arr[k - 1]
            ok = True
            for n in cone:
                o = obs.get(n, ("UNKNOWN",))
                if o[0] == "ALARM" and not act[n] <= o[1] <= act[n] + L:
                    ok = False
                if o[0] == "CLEAN" and not act[n] + L > t1:
                    ok = False
            if ok:
                return True
    return False


def rand_obs(rng, g, t0, t1):
    obs = {}
    for n, v in g.nodes.items():
        if v["kind"] in ("source", "group"):
            r = rng.random()
            obs[n] = ("ALARM", rng.randint(t0, t1)) if r < 0.45 else ("CLEAN",) if r < 0.7 else ("UNKNOWN",)
    return obs


if tf.have_z3():
    smt_bad, int_bad, exact_bad, counts, weaker = [], [], [], {True: 0, False: 0}, 0
    for case in range(CASES):
        single = case % 3 == 0
        g = rand_graph(rng, single_input=single)
        t0, t1, L = 0, rng.randint(4, 12), rng.randint(0, 2)
        obs = rand_obs(rng, g, t0, t1)
        for r in g.roots:
            b = brute_feasible(g, r, obs, t0, t1, L)
            s = tf.smt_feasible(g, r, obs, t0, t1, L)
            i = tf.interval_feasible(g, r, obs, t0, t1, L)
            counts[b] += 1
            if s != b:
                smt_bad.append((case, r, b, s))
            if b and not i:
                int_bad.append((case, r))
            weaker += i and not b
            if single and i != b:
                exact_bad.append((case, r, b, i))
    expect(not smt_bad, f"diagnosis: SMT == brute force on every root of {CASES} graphs ({counts[True]} sat, {counts[False]} unsat)", smt_bad[:3])
    expect(not int_bad, "diagnosis: interval relaxation never contradicts a satisfiable hypothesis", int_bad[:3])
    expect(not exact_bad, "diagnosis: interval relaxation is exact when observed nodes share no delay (depth one)", exact_bad[:3])
    expect(min(counts.values()) > CASES // 10, "diagnosis: both outcomes well represented")
    print(f"     interval relaxation weaker than SMT on {weaker} hypotheses (shared delays); SMT decides those")
else:
    print("skip diagnosis SMT checks: z3 not installed")

# 3. cut sets, dominators, lambda_2
cut_bad, dom_bad = [], []
for case in range(CASES // 2):
    g = rand_graph(rng)
    for c in [n for n in g.nodes if g.nodes[n]["kind"] == "consumer"]:
        cs = tf.cut_sets(g, c)
        for s in cs:
            if c not in tf.failure_cone(g, set(s)) or any(c in tf.failure_cone(g, set(s) - {x}) for x in s):
                cut_bad.append(("not failing or not minimal", case, c, s))
        for size in range(1, 4):
            for combo in itertools.combinations(g.roots, size):
                if c in tf.failure_cone(g, set(combo)) and not any(set(s) <= set(combo) for s in cs):
                    cut_bad.append(("incomplete", case, c, combo))
    h = rand_graph(rng, redundancy=True)
    for c in [n for n in h.nodes if h.nodes[n]["kind"] == "consumer"]:
        singles = {s[0] for s in tf.cut_sets(h, c, 1)}
        doms = {d for d in tf.dominators(h, c) if h.nodes[d]["root"]}
        if singles != doms:
            dom_bad.append((case, c, sorted(singles), sorted(doms)))
expect(not cut_bad, "cut sets: failing, minimal and complete up to order 3", cut_bad[:3])
expect(not dom_bad, "pure redundancy: single-root cut sets == root dominators", dom_bad[:3])
g = tf.Graph()
for n in ("source:1", "source:2", "source:3"):
    g.add(n, "source", root=True)
g.add("group:1", "group")
g.connect("source:1", "group:1", (0, 1))
g.finish()
expect(tf.algebraic_connectivity(g) == 0.0, "lambda_2 = 0 for a disconnected graph")
g2 = tf.Graph()
for n in ("source:1", "source:2"):
    g2.add(n, "source", root=True)
g2.add("group:1", "group")
g2.connect("source:1", "group:1", (0, 1))
g2.connect("source:2", "group:1", (0, 1))
g2.finish()
expect(abs(tf.algebraic_connectivity(g2) - 1.0) < 1e-6, "lambda_2 = 1 for a path of three nodes")

# 4. restoration
if tf.have_highs():
    res_bad, gaps = [], 0
    for case in range(CASES // 2):
        g = rand_graph(rng)
        failed = rng.sample(g.roots, rng.randint(1, len(g.roots)))
        repair = {r: rng.randint(1, 5) for r in failed}
        budget = rng.randint(0, sum(repair.values()))
        weights = {n: rng.randint(1, 3) for n in g.nodes if g.nodes[n]["kind"] == "consumer"}
        out = tf.restoration(g, failed, repair, budget, weights)
        p, ex, gr = out["plan"], out["exhaustive"], out["greedy"]
        if not (out["status"] == "OK" and p["check"] == "PASS" and p["value"] == ex["value"] and out["optimal_confirmed"]
                and gr["value"] <= p["value"] and out["simulation"]["timeline"][-1]["value"] == p["value"]
                and p["repair_time_ns"] <= budget):
            res_bad.append((case, out))
        gaps += out["greedy_gap"] > 0
    expect(not res_bad, f"restoration: MILP == exhaustive, checked, simulated, greedy <= MILP on {CASES // 2} instances", res_bad[:1])
    expect(gaps > 0, f"restoration: greedy is beaten on {gaps} instances")
    # the textbook case: a 2-of-3 vote needs two repairs before any value returns
    g = tf.Graph()
    for n in ("source:1", "source:2", "source:3", "source:4"):
        g.add(n, "source", root=True)
    g.add("consumer:vote", "consumer")
    g.add("consumer:aux", "consumer")
    for n in ("source:1", "source:2", "source:3"):
        g.connect(n, "consumer:vote", (0, 0))
    g.connect("source:4", "consumer:aux", (0, 0))
    g.nodes["consumer:vote"]["min"] = 2
    g.finish()
    out = tf.restoration(g, ["source:1", "source:2", "source:3", "source:4"],
                         {"source:1": 2, "source:2": 2, "source:3": 2, "source:4": 3}, 4, {"consumer:vote": 5, "consumer:aux": 1})
    expect(out["plan"]["value"] == 5 and out["greedy"]["value"] == 1 and len(out["plan"]["repairs"]) == 2,
           "2-of-3 vote: MILP repairs two voters (value 5), greedy fixes the single input first (value 1)",
           (out["plan"], out["greedy"]))
else:
    print("skip restoration MILP checks: highspy not installed")

# 5. demo run through Intelligence
os.makedirs(WORK, exist_ok=True)
run = os.path.join(WORK, "demo")
shutil.rmtree(run, ignore_errors=True)
subprocess.run([SIM, "-c", os.path.join(ROOT, "config", "demo.conf"), "-o", run, "-r", "tfpg"], capture_output=True)
subprocess.run([CHECK, run, "--host"], capture_output=True)
pol = os.path.join(WORK, "policy.json")
json.dump({"consumers": {"fusion": ["group:1"], "nav": {"requires": ["source:1", "source:2", "source:3"], "min_available": 2}},
           "propagation": {"default": ["0ms", "500ms"]}, "detection": "1s",
           "restoration": {"repair": {"source:1": "2s"}, "default_repair": "1s", "budget": "3s"}}, open(pol, "w"))
out = os.path.join(WORK, "report")
shutil.rmtree(out, ignore_errors=True)
p = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "intelligence_run.py"), run, "--mode", "host",
                    "--policy", pol, "--out", out], capture_output=True, text=True)
expect(p.returncode == 0, "demo: Intelligence report with the TFPG section", p.stderr)
if p.returncode == 0:
    rep = json.load(open(os.path.join(out, "report.json")))["tfpg"]
    statuses = {h["root"]: h["status"] for h in rep["diagnosis"]["hypotheses"]}
    expect(set(statuses.values()) <= {"CONSISTENT", "CONTRADICTED", "UNKNOWN"} and len(statuses) >= 4,
           f"demo: one hypothesis per root {statuses}")
    expect("cause:clock1" in rep["nodes"] or any(k.startswith("cause:clock") for k in rep["nodes"]),
           "demo: a shared clock domain becomes a common-cause node")
    expect(rep["structure"]["consumer:nav"]["cut_sets"] and rep["structure"]["consumer:fusion"]["dominators"],
           f"demo: cut sets and dominators reported {rep['structure']}")
    r = rep["restoration"]
    expect(r["status"] in ("OK", "NO_FAILED_ROOTS"), f"demo: restoration plan {r.get('status')}", r)
    print("     demo hypotheses:", statuses)
    print("     demo restoration:", {k: r.get(k) for k in ("failed", "status", "sequence", "greedy_gap")})

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
