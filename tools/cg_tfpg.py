#!/usr/bin/env python3
"""Timed failure propagation graph, diagnosis and restoration planning (V3.3 stage E).

Model (built from the sealed configuration and the Intelligence policy):
  * typed nodes: `source:N` (sensor stream), `group:N` (alignment group), `consumer:NAME` (declared
    in the policy, never measured), `cause:NAME` (common cause: a shared clock domain, a bus...);
  * every edge input -> node carries a propagation delay interval [lo, hi] (ns);
  * every node has a gate: it is AVAILABLE when at least `min_available` of its inputs are
    (AND = all, OR = 1, k-of-n otherwise); it FAILS once inputs - min_available + 1 inputs have
    failed (cg_logic.failure_threshold). Sources and causes are also basic events (roots).
Common causes: every clock domain shared by two or more sources becomes `cause:clock<D>`; the
policy may declare more (`common_causes`).

Diagnosis. A hypothesis is one root failing at an unknown onset time. Its failure cone and the
activation time of every node in it follow from the gates (k-th earliest failed input + edge
delay). Alarms are the earliest anomaly of each monitored node; a node is CLEAN when the run
shows it monitored without a violation, UNKNOWN otherwise. With detection latency L:
  CONTRADICTED  no onset and delays satisfy: every alarmed node in the cone alarms within
                [activation, activation + L], and every CLEAN node in the cone would only show
                after the end of the run;
  CONSISTENT    satisfiable, and every monitored node of the cone did alarm;
  UNKNOWN       satisfiable, but part of the cone is unobserved or beyond the run.
Two procedures decide satisfiability: an interval relaxation (sound for CONTRADICTED, exact when
no two observed nodes share a delay variable) and an SMT model with one variable per edge delay (z3, exact). Tests add a brute force.

Structure: minimal cut sets (sets of roots whose failure fails a consumer), dominators (nodes
on every path to a consumer) and the algebraic connectivity lambda_2 of the undirected graph
(a structural metric only).

Restoration. Given failed roots, repair durations and a time budget, choose repairs that maximise
the weighted available consumers: an exact MILP (HiGHS), checked independently by recomputing
availability from the chosen repairs with the same k-of-n rule, compared with exhaustive search
and a greedy heuristic, and replayed by a discrete-event simulation of the repair sequence.
"""
import itertools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cg_logic  # noqa: E402
from cg_logic import F, T, U, kofn  # noqa: E402

UNITS = {"ns": 1, "us": 1000, "ms": 1000000, "s": 1000000000}
DEFAULT_DELAY = (0, 1000000000)          # 0 .. 1 s per edge unless declared
DEFAULT_DETECTION = 1000000000           # an active failure shows within 1 s
MAX_ROOTS_EXHAUSTIVE = 16
MAX_CUT_ORDER = 3


class ModelError(ValueError):
    pass


def dur(v):
    if isinstance(v, int) and v >= 0:
        return v
    m = re.fullmatch(r"(\d+)(ns|us|ms|s)?", str(v).strip())
    if not m:
        raise ModelError(f"bad duration {v!r}")
    return int(m.group(1)) * UNITS[m.group(2) or "ns"]


# ---------------------------------------------------------------- model

class Graph:
    def __init__(self):
        self.nodes = {}      # id -> {"kind", "inputs": [..], "min": int, "delay": {input: (lo, hi)}, "root": bool}

    def add(self, nid, kind, root=False):
        if nid in self.nodes:
            raise ModelError(f"node {nid} declared twice")
        self.nodes[nid] = {"kind": kind, "inputs": [], "min": 0, "delay": {}, "root": root}

    def connect(self, src, dst, delay):
        if src not in self.nodes or dst not in self.nodes:
            raise ModelError(f"unknown node in edge {src} -> {dst}")
        if src in self.nodes[dst]["inputs"]:
            raise ModelError(f"duplicate edge {src} -> {dst}")
        lo, hi = delay
        if not 0 <= lo <= hi:
            raise ModelError(f"delay of {src} -> {dst} needs 0 <= lo <= hi")
        self.nodes[dst]["inputs"].append(src)
        self.nodes[dst]["delay"][src] = (lo, hi)

    def finish(self):
        for nid, n in self.nodes.items():
            if n["min"] is None or n["min"] == 0:
                n["min"] = len(n["inputs"])
            if not 0 <= n["min"] <= len(n["inputs"]):
                raise ModelError(f"{nid}: min_available outside 0..inputs")
        self.order = topo(self)
        self.roots = sorted(n for n, v in self.nodes.items() if v["root"])
        return self

    def outputs(self, nid):
        return [m for m, v in self.nodes.items() if nid in v["inputs"]]


def topo(g):
    order, state = [], {}

    def visit(n):
        if state.get(n) == 1:
            raise ModelError("dependency cycle")
        if state.get(n) == 2:
            return
        state[n] = 1
        for i in g.nodes[n]["inputs"]:
            visit(i)
        state[n] = 2
        order.append(n)
    for n in sorted(g.nodes):
        visit(n)
    return order


def build(sources, domains, groups, policy):
    """Graph from the sealed configuration (dicts as analyze_run.load_config returns them) and the
    Intelligence policy (consumers, common_causes, propagation)."""
    g = Graph()
    prop = policy.get("propagation", {})
    default = tuple(dur(x) for x in prop.get("default", DEFAULT_DELAY))
    overrides = {k: tuple(dur(x) for x in v) for k, v in prop.get("edges", {}).items()}

    def delay(a, b):
        return overrides.get(f"{a}->{b}", default)
    for s in sorted(sources):
        g.add(f"source:{s}", "source", root=True)
    by_domain = {}
    for s, conf in sorted(sources.items()):
        by_domain.setdefault(conf.get("clock_domain", conf.get("domain")), []).append(s)
    for d, members in sorted(by_domain.items(), key=lambda x: str(x[0])):
        if d is not None and len(members) >= 2:
            cid = f"cause:clock{d}"
            g.add(cid, "cause", root=True)
            for s in members:
                g.connect(cid, f"source:{s}", delay(cid, f"source:{s}"))
    for name, decl in sorted(policy.get("common_causes", {}).items()):
        if not re.fullmatch(r"[A-Za-z0-9_-]{1,48}", name) or not isinstance(decl, dict) or set(decl) - {"affects", "delay"}:
            raise ModelError("invalid common cause declaration")
        cid = f"cause:{name}"
        g.add(cid, "cause", root=True)
        d = tuple(dur(x) for x in decl.get("delay", default))
        for target in decl["affects"]:
            g.connect(cid, target, d)
    for gid, conf in sorted(groups.items()):
        nid = f"group:{gid}"
        g.add(nid, "group")
        deps = [int(conf["reference"])] + [int(x.split("@")[0]) for x in conf["members"].split(",") if x.strip()]
        for s in deps:
            g.connect(f"source:{s}", nid, delay(f"source:{s}", nid))
    consumers = policy.get("consumers", {})
    for name in sorted(consumers):
        g.add(f"consumer:{name}", "consumer")
    for name, decl in sorted(consumers.items()):
        deps, minimum = (decl["requires"], decl["min_available"]) if isinstance(decl, dict) else (decl, len(decl))
        nid = f"consumer:{name}"
        for d in deps:
            g.connect(d, nid, delay(d, nid))
        g.nodes[nid]["min"] = minimum
    # a source is available when it has not failed itself and its common causes are available
    return g.finish()


# ---------------------------------------------------------------- one k-of-n rule (G and P)

def availability(g, failed_roots):
    """Three-valued availability of every node when exactly `failed_roots` failed (G)."""
    val = {}
    for n in g.order:
        node = g.nodes[n]
        own = F if n in failed_roots else T
        gate = kofn(node["min"], [val[i] for i in node["inputs"]])
        val[n] = min(own, gate)
    return val


def failure_cone(g, failed_roots):
    """Nodes that fail when `failed_roots` fail, by failure thresholds (P). Must equal the nodes
    that availability() marks F: two code paths over one rule, checked by the tests."""
    failed = set()
    for n in g.order:
        node = g.nodes[n]
        k = cg_logic.failure_threshold(node["min"], len(node["inputs"]))
        if n in failed_roots or (node["inputs"] and sum(i in failed for i in node["inputs"]) >= k):
            failed.add(n)
    return failed


# ---------------------------------------------------------------- diagnosis

def activation_bounds(g, root):
    """Interval relaxation: [lo, hi] of each cone node's activation time relative to the onset.
    The k-th earliest failed input is monotone in every input, so the bounds are the k-th smallest
    lower and upper bounds."""
    cone = failure_cone(g, {root})
    b = {}
    for n in g.order:
        if n not in cone:
            continue
        if n == root:
            b[n] = (0, 0)
            continue
        node = g.nodes[n]
        k = cg_logic.failure_threshold(node["min"], len(node["inputs"]))
        arr = [(b[i][0] + node["delay"][i][0], b[i][1] + node["delay"][i][1]) for i in node["inputs"] if i in cone]
        los, his = sorted(x[0] for x in arr), sorted(x[1] for x in arr)
        b[n] = (los[k - 1], his[k - 1])
    return cone, b


def interval_feasible(g, root, obs, t0, t1, L):
    """Sound for infeasibility: False means no onset/delays exist (CONTRADICTED). Each node is bounded
    on its own, so delays shared by two observed nodes are relaxed; the SMT model decides those."""
    cone, b = activation_bounds(g, root)
    lo, hi = t0 - L, t1                         # tau + L >= t0, tau <= t1 (as in the SMT model)
    for n in cone:
        o = obs.get(n, ("UNKNOWN",))
        dlo, dhi = b[n]
        if o[0] == "ALARM":
            lo, hi = max(lo, o[1] - L - dhi), min(hi, o[1] - dlo)
        elif o[0] == "CLEAN":
            lo = max(lo, t1 - L - dhi + 1)     # activation + L > t1 must be possible
    return lo <= hi


def smt_feasible(g, root, obs, t0, t1, L):
    """Exact: one integer variable per edge delay, per activation time and for the onset."""
    import z3
    cone = failure_cone(g, {root})
    s = z3.Solver()
    tau = z3.Int("tau")
    s.add(tau <= t1)
    act = {root: tau}
    for n in g.order:
        if n not in cone or n == root:
            continue
        node = g.nodes[n]
        k = cg_logic.failure_threshold(node["min"], len(node["inputs"]))
        arr = []
        for i in node["inputs"]:
            if i in cone:
                d = z3.Int(f"d[{i}->{n}]")
                lo, hi = node["delay"][i]
                s.add(d >= lo, d <= hi)
                arr.append(act[i] + d)
        a = z3.Int(f"a[{n}]")
        s.add(z3.Or([a == x for x in arr]))
        s.add(z3.Sum([z3.If(x <= a, 1, 0) for x in arr]) >= k)
        s.add(z3.Sum([z3.If(x < a, 1, 0) for x in arr]) <= k - 1)
        act[n] = a
    for n in cone:
        o = obs.get(n, ("UNKNOWN",))
        if o[0] == "ALARM":
            s.add(act[n] <= o[1], o[1] <= act[n] + L)
        elif o[0] == "CLEAN":
            s.add(act[n] + L > t1)
    s.add(tau + L >= t0)
    return s.check() == z3.sat


def have_z3():
    try:
        import z3  # noqa: F401
        return True
    except ImportError:
        return False


def diagnose(g, obs, t0, t1, L=DEFAULT_DETECTION, use_smt=None):
    """One hypothesis per root. obs: node -> ("ALARM", t) | ("CLEAN",) | ("UNKNOWN",)."""
    use_smt = have_z3() if use_smt is None else use_smt
    alarmed = {n for n, o in obs.items() if o[0] == "ALARM"}
    out = []
    for r in g.roots:
        cone = failure_cone(g, {r})
        relaxed = interval_feasible(g, r, obs, t0, t1, L)
        if not relaxed:
            sat, method = False, "INTERVAL"
        elif use_smt:
            sat, method = smt_feasible(g, r, obs, t0, t1, L), "SMT"
        else:
            sat, method = True, "INTERVAL_RELAXED"
        monitored = [n for n in cone if g.nodes[n]["kind"] in ("source", "group")]
        if not sat:
            status = "CONTRADICTED"
        elif all(obs.get(n, ("UNKNOWN",))[0] == "ALARM" for n in monitored) and method != "INTERVAL_RELAXED":
            status = "CONSISTENT"
        else:
            status = "UNKNOWN"
        out.append({"root": r, "status": status, "method": method, "cone": sorted(cone),
                    "explains": sorted(alarmed & cone), "unexplained": sorted(alarmed - cone)})
    single = [h["root"] for h in out if h["status"] != "CONTRADICTED" and not h["unexplained"]]
    return {"hypotheses": out, "single_root_candidates": single,
            "note": "Single-fault hypotheses; none of them is a causal proof. A run with several "
                    "independent faults leaves alarms unexplained by any single root."}


# ---------------------------------------------------------------- structure

def cut_sets(g, consumer, max_order=MAX_CUT_ORDER):
    """Minimal sets of roots (up to max_order) whose failure fails the consumer."""
    found = []
    for size in range(1, max_order + 1):
        for combo in itertools.combinations(g.roots, size):
            s = set(combo)
            if any(set(c) <= s for c in found):
                continue
            if consumer in failure_cone(g, s):
                found.append(combo)
    return [list(c) for c in found]


def dominators(g, target):
    """Nodes on every path from the roots to target (iterative data-flow on the DAG)."""
    entry = "<roots>"
    preds = {n: list(v["inputs"]) or [entry] for n, v in g.nodes.items()}
    dom = {entry: {entry}}
    for n in g.order:
        sets = [dom[p] for p in preds[n]]
        dom[n] = {n} | set.intersection(*sets)
    return sorted(dom[target] - {entry, target})


def algebraic_connectivity(g):
    """lambda_2 of the undirected dependency graph; None when numpy is not installed."""
    try:
        import numpy as np
    except ImportError:
        return None
    ids = sorted(g.nodes)
    idx = {n: i for i, n in enumerate(ids)}
    lap = np.zeros((len(ids), len(ids)))
    for n, v in g.nodes.items():
        for i in v["inputs"]:
            a, b = idx[n], idx[i]
            lap[a, b] -= 1
            lap[b, a] -= 1
            lap[a, a] += 1
            lap[b, b] += 1
    if len(ids) < 2:
        return 0.0
    ev = sorted(np.linalg.eigvalsh(lap))
    return round(float(max(ev[1], 0.0)), 6)


# ---------------------------------------------------------------- restoration

def value_of(g, failed, repaired, weights):
    val = availability(g, set(failed) - set(repaired))
    return sum(w for c, w in weights.items() if val[c] == T)


def plan_exhaustive(g, failed, repair, budget, weights):
    best = None
    for size in range(len(failed) + 1):
        for combo in itertools.combinations(sorted(failed), size):
            cost = sum(repair[r] for r in combo)
            if cost > budget:
                continue
            key = (value_of(g, failed, combo, weights), -cost)
            if best is None or key > best[0]:
                best = (key, list(combo))
    return {"repairs": best[1], "value": best[0][0], "repair_time_ns": -best[0][1], "method": "EXHAUSTIVE"}


def plan_greedy(g, failed, repair, budget, weights):
    """Repeatedly take the affordable repair with the best value gain per unit of repair time."""
    chosen, spent = [], 0
    while True:
        base = value_of(g, failed, chosen, weights)
        best = None
        for r in sorted(set(failed) - set(chosen)):
            if spent + repair[r] > budget:
                continue
            gain = value_of(g, failed, chosen + [r], weights) - base
            key = (gain / max(repair[r], 1), -repair[r], r)
            if gain > 0 and (best is None or key > best[0]):
                best = (key, r)
        if best is None:
            break
        chosen.append(best[1])
        spent += repair[best[1]]
    return {"repairs": chosen, "value": value_of(g, failed, chosen, weights), "repair_time_ns": spent, "method": "GREEDY"}


def plan_milp(g, failed, repair, budget, weights):
    """max sum w_c y_c - eps * repair time  s.t.  repair time <= budget,
    y_n <= own(n), min_n * y_n <= sum of y over inputs; x, y binary."""
    import highspy
    h = highspy.Highs()
    h.setOptionValue("output_flag", False)
    inf = highspy.kHighsInf
    col = {}

    def var(name, cost):
        col[name] = h.getNumCol()
        h.addVar(0, 1)
        h.changeColCost(col[name], cost)
        h.changeColIntegrality(col[name], highspy.HighsVarType.kInteger)
    total = sum(repair[r] for r in failed) or 1
    eps = 1.0 / (2 * (total + 1))
    for r in sorted(failed):
        var(("x", r), eps * repair[r])                       # minimise: -value + eps * time
    for n in g.order:
        var(("y", n), -float(weights.get(n, 0)))
    h.addRow(-inf, budget, len(failed), [col[("x", r)] for r in sorted(failed)], [float(repair[r]) for r in sorted(failed)])
    for n in g.order:
        node = g.nodes[n]
        y = col[("y", n)]
        if n in failed:
            h.addRow(-inf, 0, 2, [y, col[("x", n)]], [1.0, -1.0])      # y <= x
        if node["inputs"] and node["min"] > 0:
            idx = [y] + [col[("y", i)] for i in node["inputs"]]
            h.addRow(-inf, 0, len(idx), idx, [float(node["min"])] + [-1.0] * len(node["inputs"]))
    h.changeObjectiveSense(highspy.ObjSense.kMinimize)
    h.run()
    if h.getModelStatus() != highspy.HighsModelStatus.kOptimal:
        raise ModelError(f"MILP not optimal: {h.modelStatusToString(h.getModelStatus())}")
    sol = h.getSolution().col_value
    chosen = [r for r in sorted(failed) if sol[col[("x", r)]] > 0.5]
    claimed = sum(weights.get(n, 0) for n in g.order if sol[col[("y", n)]] > 0.5)
    return {"repairs": chosen, "claimed_value": claimed, "value": value_of(g, failed, chosen, weights),
            "repair_time_ns": sum(repair[r] for r in chosen), "method": "MILP_HIGHS"}


def have_highs():
    try:
        import highspy  # noqa: F401
        return True
    except ImportError:
        return False


def simulate(g, failed, repairs, repair, weights):
    """Discrete-event simulation: one crew repairs in the given order; after each completion the
    availability of every consumer is recomputed with the k-of-n rule."""
    t, done, events = 0, [], [{"t_ns": 0, "value": value_of(g, failed, [], weights), "available": avail_list(g, failed, [])}]
    area = 0
    for r in repairs:
        cur = value_of(g, failed, done, weights)
        area += cur * repair[r]
        t += repair[r]
        done.append(r)
        events.append({"t_ns": t, "repaired": r, "value": value_of(g, failed, done, weights),
                       "available": avail_list(g, failed, done)})
    return {"timeline": events, "end_ns": t, "value_time_area": area}


def avail_list(g, failed, done):
    val = availability(g, set(failed) - set(done))
    return sorted(n for n in g.nodes if g.nodes[n]["kind"] == "consumer" and val[n] == T)


def order_repairs(g, failed, chosen, repair, weights):
    """Sequence the chosen repairs: earliest value first (greedy on value per time, then by name)."""
    left, seq = list(chosen), []
    while left:
        base = value_of(g, failed, seq, weights)
        r = max(left, key=lambda x: ((value_of(g, failed, seq + [x], weights) - base) / max(repair[x], 1), -repair[x], x))
        seq.append(r)
        left.remove(r)
    return seq


def restoration(g, failed, repair, budget, weights):
    failed = sorted(failed)
    weights = weights or {n: 1 for n in g.nodes if g.nodes[n]["kind"] == "consumer"}
    out = {"failed": failed, "budget_ns": budget, "weights": weights}
    small = len(failed) <= MAX_ROOTS_EXHAUSTIVE
    exact = plan_exhaustive(g, failed, repair, budget, weights) if small else None
    if have_highs():
        plan = plan_milp(g, failed, repair, budget, weights)
        # independent check: the MILP's own claim and the k-of-n recomputation must agree
        plan["check"] = "PASS" if plan["claimed_value"] == plan["value"] and plan["repair_time_ns"] <= budget else "FAIL"
    elif exact is not None:
        plan = dict(exact, check="PASS")
    else:
        return dict(out, status="SOLVER_UNAVAILABLE")
    greedy = plan_greedy(g, failed, repair, budget, weights)
    seq = order_repairs(g, failed, plan["repairs"], repair, weights)
    sim = simulate(g, failed, seq, repair, weights)
    if sim["timeline"][-1]["value"] != plan["value"]:
        plan["check"] = "FAIL"
    out.update(status="OK" if plan["check"] == "PASS" else "CHECK_FAILED", plan=plan, sequence=seq, simulation=sim,
               greedy=greedy, exhaustive=exact,
               optimal_confirmed=None if exact is None else exact["value"] == plan["value"],
               greedy_gap=plan["value"] - greedy["value"])
    return out
