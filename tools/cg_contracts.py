#!/usr/bin/env python3
"""Temporal contracts over a sealed run: a bounded MTL with PASS / FAIL / UNKNOWN (V3.3 stage D2).

    cg_contracts.py RUN --mode host|qnx CONTRACTS [--stream] [--quota N] [--json OUT]

CONTRACTS is a text file, one contract per line (`#` starts a comment):

    contract imu_fresh:   always[1s, inf] fresh(IMU) <= 30ms
    contract gps_gap:     always gap(GPS) <= 250ms
    contract recover:     response(event(GAP_CONFIRMED, IMU), event(SOURCE_RECOVERED, IMU), 500ms)
    contract aligned:     always pass(1)
    contract evidence:    completeness(1) >= 0.95
    contract two_of_three: always kofn(2, gap(IMU) <= 20ms, gap(RADAR) <= 60ms, gap(GPS) <= 120ms)

Formulas
    f ::= f -> f | f or f | f and f | not f | (f)
        | always[I] f | eventually[I] f          I = [a, b] with durations, b may be inf; default [0, inf]
        | kofn(k, f, f, ...)                     at least k of the operands hold
        | true | false | ATOM
    ATOM ::= event(TYPE[, SOURCE])               an event of that type (and source) at this instant
           | fresh(SOURCE) <= D                  age of the newest accepted sample, from its mapped capture time
           | gap(SOURCE) <= D                    time since the source's last accepted arrival
           | closed(G)                           a window of group G closes at this instant
           | pass(G)                             no window of G closes now with a verdict other than PASS
           | complete(G)                         no window of G closes now with evidence other than COMPLETE
    Top-level forms: f; response(p, q, D) = always (p -> eventually[0, D] q); completeness(G) >= R.

Semantics. Time is the monitor's arrival time in integer nanoseconds over the run's observation
interval [T0, T1) (first to last event). Values are Kleene T / U / F. Every signal is a step
function, so the evaluation is exact (no sampling). A contract's verdict is the formula's value at T0.
UNKNOWN comes only from missing knowledge, never from a failure:
  * a window verdict INDETERMINATE (or evidence UNKNOWN in a legacy run) makes pass/complete U there;
  * an accepted sample from an unmapped clock makes fresh() U until the next mapped sample;
  * a bounded operator [a, b] whose range reaches past T1 sees U there (the run stopped; the future
    is not known). An unbounded operator (b = inf) ranges over the run only: the finished run is a
    closed world. During streaming, before the end, everything beyond the frontier is U.
  * completeness(G) >= R is PASS if COMPLETE/total >= R, FAIL if (COMPLETE + UNKNOWN)/total < R.
Contracts describe what the monitor accepted: a sample lost before acceptance is a real gap.

Three evaluators agree by construction and by test (tests/tools/test_contracts.py):
  offline  whole-signal interval algebra (exact, memory proportional to the run);
  stream   incremental transducers fed in arrival order, a decision is final as soon as it is known,
           memory bounded by the operators' horizons; a contract whose buffers exceed --quota ends
           RESOURCE_LIMIT, never PASS or FAIL;
  brute    per-nanosecond definition on small traces (tests only).
"""
import argparse
import json
import os
import re
import sys
from fractions import Fraction

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

F, U, T = 0, 1, 2
NAMES = {T: "PASS", F: "FAIL", U: "UNKNOWN"}
INF = None
UNITS = {"ns": 1, "us": 1000, "ms": 1000000, "s": 1000000000}


class ContractError(ValueError):
    pass


# ---------------------------------------------------------------- parser

TOKEN = re.compile(r"\s*(->|<=|>=|[()\[\],]|[A-Za-z_][A-Za-z0-9_]*|\d+(?:\.\d+)?(?:ns|us|ms|s)?)")


def tokenize(text):
    pos, out = 0, []
    text = text.rstrip()
    while pos < len(text):
        m = TOKEN.match(text, pos)
        if not m or m.end() == pos:
            raise ContractError(f"unexpected text at {text[pos:pos + 12]!r}")
        out.append(m.group(1))
        pos = m.end()
    return out


def duration(tok):
    m = re.fullmatch(r"(\d+)(ns|us|ms|s)?", tok or "")
    if not m:
        raise ContractError(f"bad duration {tok!r} (integer with ns/us/ms/s)")
    return int(m.group(1)) * UNITS[m.group(2) or "ns"]


class Parser:
    def __init__(self, tokens, sources):
        self.t, self.i, self.sources = tokens, 0, sources

    def peek(self):
        return self.t[self.i] if self.i < len(self.t) else None

    def take(self, want=None):
        tok = self.peek()
        if tok is None or (want is not None and tok != want):
            raise ContractError(f"expected {want or 'more'}, found {tok!r}")
        self.i += 1
        return tok

    def source(self):
        tok = self.take()
        if tok.isdigit():
            return int(tok)
        if tok not in self.sources:
            raise ContractError(f"unknown source {tok!r}")
        return self.sources[tok]

    def top(self):
        if self.peek() == "response":
            self.take()
            self.take("(")
            p = self.formula()
            self.take(",")
            q = self.formula()
            self.take(",")
            d = duration(self.take())
            self.take(")")
            node = ("always", 0, INF, ("or", ("not", p), ("eventually", 0, d, q)))
        elif self.peek() == "completeness":
            self.take()
            self.take("(")
            g = int(self.take())
            self.take(")")
            self.take(">=")
            node = ("completeness", g, Fraction(self.take()))
        else:
            node = self.formula()
        if self.peek() is not None:
            raise ContractError(f"unexpected {self.peek()!r}")
        return node

    def formula(self):
        left = self.disj()
        if self.peek() == "->":
            self.take()
            return ("or", ("not", left), self.formula())
        return left

    def disj(self):
        node = self.conj()
        while self.peek() == "or":
            self.take()
            node = ("or", node, self.conj())
        return node

    def conj(self):
        node = self.unary()
        while self.peek() == "and":
            self.take()
            node = ("and", node, self.unary())
        return node

    def interval(self):
        if self.peek() != "[":
            return 0, INF
        self.take("[")
        a = duration(self.take())
        self.take(",")
        tok = self.take()
        b = INF if tok == "inf" else duration(tok)
        self.take("]")
        if b is not INF and b < a:
            raise ContractError("interval [a, b] needs a <= b")
        return a, b

    def unary(self):
        tok = self.peek()
        if tok == "not":
            self.take()
            return ("not", self.unary())
        if tok in ("always", "eventually"):
            self.take()
            a, b = self.interval()
            return (tok, a, b, self.unary())
        if tok == "(":
            self.take()
            node = self.formula()
            self.take(")")
            return node
        if tok == "kofn":
            self.take()
            self.take("(")
            k = int(self.take())
            ops = []
            while self.peek() == ",":
                self.take()
                ops.append(self.formula())
            self.take(")")
            if not 0 <= k <= len(ops) or not ops:
                raise ContractError("kofn(k, f1..fn) needs 0 <= k <= n, n >= 1")
            return ("kofn", k, tuple(ops))
        return self.atom()

    def atom(self):
        tok = self.take()
        if tok in ("true", "false"):
            return ("const", T if tok == "true" else F)
        if tok == "event":
            self.take("(")
            etype = self.take()
            src = None
            if self.peek() == ",":
                self.take()
                src = self.source()
            self.take(")")
            return ("event", etype, src)
        if tok in ("fresh", "gap"):
            self.take("(")
            src = self.source()
            self.take(")")
            self.take("<=")
            return (tok, src, duration(self.take()))
        if tok in ("closed", "pass", "complete"):
            self.take("(")
            g = int(self.take())
            self.take(")")
            return (tok, g)
        raise ContractError(f"unknown atom {tok!r}")


def parse_contracts(text, sources):
    out = []
    for lineno, line in enumerate(text.splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        m = re.fullmatch(r"contract\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.+)", line)
        if not m:
            raise ContractError(f"line {lineno}: expected 'contract NAME: FORMULA'")
        if any(name == m.group(1) for name, _ in out):
            raise ContractError(f"line {lineno}: contract {m.group(1)} defined twice")
        try:
            out.append((m.group(1), Parser(tokenize(m.group(2)), sources).top()))
        except ContractError as exc:
            raise ContractError(f"line {lineno}: {exc}") from None
    return out


# ---------------------------------------------------------------- trace

def trace_from_run(run):
    """The observation: events and window closes, in arrival order, plus the interval [T0, T1)."""
    events = [(e["arrival_ns"], e["event_type"], e["source_id"], e["map_valid"], e["age_ns"])
              for e in run["events"]]
    closes = [(w["closed_arrival_ns"], w["group_id"], w["verdict"], w["evidence"]) for w in run["windows"]]
    times = [e[0] for e in events] + [c[0] for c in closes]
    if not times:
        raise ContractError("the run has no events")
    return {"events": events, "closes": closes, "t0": min(times), "t1": max(times) + 1}


# ---------------------------------------------------------------- offline: interval algebra
# A signal is a list of (start, end, value) covering [t0, t1) without gaps, adjacent values distinct.

def normalize(segs):
    out = []
    for s, e, v in segs:
        if e <= s:
            continue
        if out and out[-1][2] == v and out[-1][1] == s:
            out[-1] = (out[-1][0], e, v)
        else:
            out.append((s, e, v))
    return out


def from_points(t0, t1, base, points):
    """base everywhere, points[t] at the single instant t (the minimum if several)."""
    segs, cur = [], t0
    for t in sorted(points):
        if t0 <= t < t1:
            segs.append((cur, t, base))
            segs.append((t, t + 1, points[t]))
            cur = t + 1
    segs.append((cur, t1, base))
    return normalize(segs)


def pointwise(fn, sigs, t0, t1):
    cuts = sorted({t0, t1} | {s for sig in sigs for s, _, _ in sig})
    idx, segs = [0] * len(sigs), []
    for s, e in zip(cuts, cuts[1:]):
        vals = []
        for k, sig in enumerate(sigs):
            while sig[idx[k]][1] <= s:
                idx[k] += 1
            vals.append(sig[idx[k]][2])
        segs.append((s, e, fn(vals)))
    return normalize(segs)


def kofn_value(k, vals):
    true = sum(v == T for v in vals)
    maybe = sum(v == U for v in vals)
    return T if true >= k else (F if true + maybe < k else U)


def union(intervals):
    out = []
    for s, e in sorted(intervals):
        if out and s <= out[-1][1]:
            out[-1][1] = max(out[-1][1], e)
        else:
            out.append([s, e])
    return out


def eventually_sig(sig, a, b, t0, t1, closed):
    """value(t) = max of sig over [t+a, t+b]; beyond t1: U if bounded or open world, else nothing."""
    tail = U if (b is not INF or not closed) else F
    ext = sig + [(t1, (t1 + b + 1) if b is not INF else t1 + a + 1, tail)]
    big = 1 << 62
    regions = {}
    for level in (T, U):
        regions[level] = union([(s - (b if b is not INF else big), e - a) for s, e, v in ext if v >= level])
    segs = [(t0, t1, F)]
    for level in (U, T):
        for s, e in regions[level]:
            s, e = max(s, t0), min(e, t1)
            if s < e:
                segs = paint(segs, s, e, level)
    return normalize(segs)


def paint(segs, s, e, v):
    out = []
    for a, b, w in segs:
        if b <= s or a >= e:
            out.append((a, b, w))
            continue
        if a < s:
            out.append((a, s, w))
        out.append((max(a, s), min(b, e), v))
        if b > e:
            out.append((e, b, w))
    return out


def atom_offline(node, tr, t0, t1):
    kind = node[0]
    if kind == "const":
        return [(t0, t1, node[1])]
    if kind == "event":
        pts = {ev[0]: T for ev in tr["events"] if ev[1] == node[1] and (node[2] is None or ev[2] == node[2])}
        return from_points(t0, t1, F, pts)
    if kind in ("closed", "pass", "complete"):
        pts = {}
        for t, g, verdict, evidence in tr["closes"]:
            if g != node[1]:
                continue
            if kind == "closed":
                v = T
            elif kind == "pass":
                v = {"PASS": T, "FAIL": F}.get(verdict, U)
            else:
                v = {"COMPLETE": T, "PARTIAL": F}.get(evidence, U)
            pts[t] = min(pts.get(t, T), v)
        return from_points(t0, t1, F if kind == "closed" else T, pts)
    # fresh / gap: walk the accepts of the source
    src, d = node[1], node[2]
    segs, cur, value = [], t0, F
    best, pending = None, False      # newest mapped capture time; unmapped sample since
    accepts = [ev for ev in tr["events"] if ev[1] == "ACCEPT" and ev[2] == src]
    for i, (t, _, _, mapped, age) in enumerate(accepts):
        segs.append((cur, t, value))  # value holds until this arrival (with its own expiry below)
        if kind == "gap":
            last = t
        elif mapped:
            cap = t - age
            best = cap if best is None else max(best, cap)
            pending = False
        else:
            pending = True
        nxt = accepts[i + 1][0] if i + 1 < len(accepts) else t1
        if kind == "gap":
            expire = last + d + 1
            segs += [(t, min(expire, nxt), T), (min(expire, nxt), nxt, F)]
            value = F
        else:
            expire = best + d + 1 if best is not None else t
            low = U if pending else F
            segs += [(t, max(t, min(expire, nxt)), T), (max(t, min(expire, nxt)), nxt, low)]
            value = low
        cur = nxt
    segs.append((cur, t1, value))
    segs = [(max(s, t0), min(e, t1), v) for s, e, v in segs]
    return normalize(segs)


def offline_sig(node, tr, t0, t1, closed):
    kind = node[0]
    if kind == "not":
        return [(s, e, 2 - v) for s, e, v in offline_sig(node[1], tr, t0, t1, closed)]
    if kind in ("and", "or"):
        fn = min if kind == "and" else max
        return pointwise(fn, [offline_sig(node[1], tr, t0, t1, closed), offline_sig(node[2], tr, t0, t1, closed)], t0, t1)
    if kind == "kofn":
        return pointwise(lambda vs: kofn_value(node[1], vs), [offline_sig(o, tr, t0, t1, closed) for o in node[2]], t0, t1)
    if kind == "eventually":
        return eventually_sig(offline_sig(node[3], tr, t0, t1, closed), node[1], node[2], t0, t1, closed)
    if kind == "always":
        inner = [(s, e, 2 - v) for s, e, v in offline_sig(node[3], tr, t0, t1, closed)]
        return [(s, e, 2 - v) for s, e, v in eventually_sig(inner, node[1], node[2], t0, t1, closed)]
    return atom_offline(node, tr, t0, t1)


def completeness(node, tr):
    g, ratio = node[1], node[2]
    rows = [c for c in tr["closes"] if c[1] == g]
    if not rows:
        return U, {"windows": 0}
    done = sum(c[3] == "COMPLETE" for c in rows)
    unknown = sum(c[3] not in ("COMPLETE", "PARTIAL") for c in rows)
    lo, hi = Fraction(done, len(rows)), Fraction(done + unknown, len(rows))
    v = T if lo >= ratio else (F if hi < ratio else U)
    return v, {"windows": len(rows), "complete": done, "unknown": unknown}


def first_time(sig, value, lo, hi):
    """Earliest instant in [lo, hi) where the signal has this value."""
    for s, e, v in sig:
        if v == value and e > lo and s < hi:
            return max(s, lo)
    return None


def evaluate_offline(contracts, tr):
    out = []
    for name, node in contracts:
        if node[0] == "completeness":
            v, detail = completeness(node, tr)
            out.append({"name": name, "verdict": NAMES[v], **detail})
            continue
        sig = offline_sig(node, tr, tr["t0"], tr["t1"], closed=True)
        rec = {"name": name, "verdict": NAMES[sig[0][2]]}
        if node[0] == "always":
            # where the obligation was broken (or could not be decided) inside its own range
            inner = offline_sig(node[3], tr, tr["t0"], tr["t1"], closed=True)
            lo = tr["t0"] + node[1]
            hi = tr["t1"] if node[2] is INF else min(tr["t1"], tr["t0"] + node[2] + 1)
            rec["first_fail_ns"] = first_time(inner, F, lo, hi)
            rec["first_unknown_ns"] = first_time(inner, U, lo, hi)
        out.append(rec)
    return out


# ---------------------------------------------------------------- stream: incremental transducers
# Each node turns input segments known up to a frontier into output segments known up to its own
# frontier. Nothing is revised: an emitted segment is final. buffered() counts held segments.

class Quota(Exception):
    pass


class Node:
    def __init__(self):
        self.out, self.frontier = [], None

    def emit(self, s, e, v):
        if e <= s:
            return
        if self.out and self.out[-1][2] == v and self.out[-1][1] == s:
            self.out[-1] = (self.out[-1][0], e, v)
        else:
            self.out.append((s, e, v))
        self.frontier = e

    def take(self):
        segs, self.out = self.out, []
        return segs


class AtomNode(Node):
    """Values at instants < now are final once every observation with time < now was fed."""

    def __init__(self, node, t0):
        super().__init__()
        self.node, self.cur, self.t0 = node, t0, t0
        self.best, self.pending, self.last = None, False, None
        self.points = {}

    def value_at(self, t):
        kind = self.node[0]
        if kind == "const":
            return self.node[1]
        if kind == "event":
            return self.points.get(t, F)
        if kind in ("closed", "pass", "complete"):
            return self.points.get(t, F if kind == "closed" else T)
        if kind == "gap":
            return T if self.last is not None and t <= self.last + self.node[2] else F
        if self.best is not None and t <= self.best + self.node[2]:
            return T
        return U if self.pending else F

    def advance(self, now):
        """Emit [cur, now): the state is constant between observations except for expiry instants."""
        while self.cur < now:
            v = self.value_at(self.cur)
            end = now
            kind = self.node[0]
            if kind in ("event", "closed", "pass", "complete"):
                nxt = [t for t in self.points if self.cur < t < now]
                end = self.cur + 1 if self.cur in self.points else min(nxt + [now])
            elif kind == "gap" and self.last is not None and self.cur <= self.last + self.node[2]:
                end = min(now, self.last + self.node[2] + 1)
            elif kind == "fresh" and self.best is not None and self.cur <= self.best + self.node[2]:
                end = min(now, self.best + self.node[2] + 1)
            self.emit(self.cur, end, v)
            self.cur = end
        self.points = {t: v for t, v in self.points.items() if t >= now}

    def observe(self, obs):
        kind = self.node[0]
        if obs[0] == "E":
            _, t, etype, src, mapped, age = obs
            if kind == "event" and etype == self.node[1] and (self.node[2] is None or src == self.node[2]):
                self.points[t] = T
            if etype == "ACCEPT" and kind in ("fresh", "gap") and src == self.node[1]:
                if kind == "gap":
                    self.last = t
                elif mapped:
                    cap = t - age
                    self.best = cap if self.best is None else max(self.best, cap)
                    self.pending = False
                else:
                    self.pending = True
        else:
            _, t, g, verdict, evidence = obs
            if kind in ("closed", "pass", "complete") and g == self.node[1]:
                v = T if kind == "closed" else (
                    {"PASS": T, "FAIL": F}.get(verdict, U) if kind == "pass" else {"COMPLETE": T, "PARTIAL": F}.get(evidence, U))
                self.points[t] = min(self.points.get(t, T), v)

    def buffered(self):
        return len(self.points)


class MapNode(Node):
    def __init__(self, fn, kids, t0):
        super().__init__()
        self.fn, self.kids, self.bufs, self.cur = fn, kids, [[] for _ in kids], t0

    def advance(self):
        for k, kid in enumerate(self.kids):
            self.bufs[k] += kid.take()
        while all(self.bufs):
            end = min(b[0][1] for b in self.bufs)
            self.emit(self.cur, end, self.fn([b[0][2] for b in self.bufs]))
            self.cur = end
            for b in self.bufs:
                if b[0][1] == end:
                    b.pop(0)
                else:
                    b[0] = (end, b[0][1], b[0][2])

    def buffered(self):
        return sum(len(b) for b in self.bufs)


class EventuallyNode(Node):
    """value(t) = max of input over [t+a, t+b]. Bounded: final once input is known up to t+b, memory
    is the input segments inside one window. Unbounded: a T decides everything up to it; otherwise
    only the position of the last U is kept, and the rest is decided at the end."""

    def __init__(self, a, b, kid, t0):
        super().__init__()
        self.a, self.b, self.kid, self.cur, self.known = a, b, kid, t0, t0
        self.buf = []                    # bounded: input segments from cur + a on
        self.last_u = None               # unbounded: latest instant with input U
        self.undecided_from = t0

    def advance(self):
        segs = self.kid.take()
        if not segs:
            return
        self.known = segs[-1][1]
        if self.b is INF:
            for s, e, v in segs:
                if v == T:
                    self.emit(self.undecided_from, max(self.undecided_from, e - self.a), T)
                    self.undecided_from = max(self.undecided_from, e - self.a)
                elif v == U:
                    self.last_u = e - 1
            return
        self.buf += segs
        upto = self.known - self.b      # outputs for t < upto are final
        while self.cur < upto:
            lo, hi = self.cur + self.a, self.cur + self.b
            best = F
            nxt = upto
            for s, e, v in self.buf:
                if e <= lo or s > hi:
                    continue
                best = max(best, v)
            # the value can change only when a segment boundary enters or leaves the window
            for s, e, v in self.buf:
                for c in (s - self.b, e - self.a):
                    if self.cur < c < nxt:
                        nxt = c
            self.emit(self.cur, nxt, best)
            self.cur = nxt
            while self.buf and self.buf[0][1] <= self.cur + self.a:
                self.buf.pop(0)

    def finish(self, t1, closed):
        """End of the run (closed) or of the prefix (open): the future is F (unbounded, closed) or U."""
        self.advance()                  # what the child emitted at its own end
        if self.b is INF:
            tail = U if not closed else None
            s = self.undecided_from
            if s < t1:
                if tail == U:
                    self.emit(s, t1, U)
                else:
                    # suffix max over [t+a, t1): U up to last_u - a, F after
                    edge = self.last_u - self.a + 1 if self.last_u is not None else s
                    self.emit(s, max(s, min(edge, t1)), U)
                    self.emit(max(s, min(edge, t1)), t1, F)
            return
        self.kid.out.append((self.known, t1 + self.b + 1, U))
        self.known = t1 + self.b + 1
        self.buf += self.kid.take()
        upto = t1
        while self.cur < upto:
            lo, hi = self.cur + self.a, self.cur + self.b
            best, nxt = F, upto
            for s, e, v in self.buf:
                if not (e <= lo or s > hi):
                    best = max(best, v)
                for c in (s - self.b, e - self.a):
                    if self.cur < c < nxt:
                        nxt = c
            self.emit(self.cur, nxt, best)
            self.cur = nxt

    def buffered(self):
        return len(self.buf)


class Stream:
    """One contract evaluated online. feed() takes observations in time order."""

    def __init__(self, node, t0, quota):
        self.t0, self.quota, self.atoms, self.nodes = t0, quota, [], []
        self.verdict, self.decided_at, self.peak = None, None, 0
        if node[0] == "always":           # always = not eventually not
            node = ("not", ("eventually", node[1], node[2], ("not", node[3])))
        self.root = self.build(node)

    def build(self, node):
        kind = node[0]
        if kind == "not":
            n = MapNode(lambda vs: 2 - vs[0], [self.build(node[1])], self.t0)
        elif kind in ("and", "or"):
            n = MapNode(min if kind == "and" else max, [self.build(node[1]), self.build(node[2])], self.t0)
        elif kind == "kofn":
            k = node[1]
            n = MapNode(lambda vs, k=k: kofn_value(k, vs), [self.build(o) for o in node[2]], self.t0)
        elif kind == "always":
            return self.build(("not", ("eventually", node[1], node[2], ("not", node[3]))))
        elif kind == "eventually":
            n = EventuallyNode(node[1], node[2], self.build(node[3]), self.t0)
        else:
            n = AtomNode(node, self.t0)
            self.atoms.append(n)
        self.nodes.append(n)
        return n

    def step(self, now):
        for a in self.atoms:
            a.advance(now)
        for n in self.nodes:            # children are built (and listed) before parents
            if not isinstance(n, AtomNode):
                n.advance()
        self.check(now)

    def check(self, now):
        held = sum(n.buffered() for n in self.nodes)
        self.peak = max(self.peak, held)
        if self.quota is not None and held > self.quota:
            raise Quota()
        if self.verdict is None and self.root.out and self.root.out[0][0] == self.t0:
            self.verdict, self.decided_at = self.root.out[0][2], now
        self.root.out = []

    def feed(self, obs):
        self.step(obs[1])
        for a in self.atoms:
            a.observe(obs)

    def finish(self, t1, closed=True):
        self.step(t1)
        for n in self.nodes:
            if isinstance(n, EventuallyNode):
                n.finish(t1, closed)
            elif not isinstance(n, AtomNode):
                n.advance()
        self.check(t1)
        return self.verdict


def observations(tr):
    """Events and window closes merged in time order (a close sorts after the events of its instant)."""
    obs = [("E",) + ev for ev in tr["events"]] + [("W",) + c for c in tr["closes"]]
    obs.sort(key=lambda o: (o[1], o[0] == "W"))
    return obs


def evaluate_stream(contracts, tr, quota=None, prefix=None):
    """Online evaluation. prefix: stop at that time without closing the world (all future U)."""
    out = []
    for name, node in contracts:
        if node[0] == "completeness":
            v, detail = completeness(node, tr)
            out.append({"name": name, "verdict": NAMES[v], **detail})
            continue
        st = Stream(node, tr["t0"], quota)
        try:
            for o in observations(tr):
                if prefix is not None and o[1] >= prefix:
                    break
                st.feed(o)
            v = st.finish(prefix if prefix is not None else tr["t1"], closed=prefix is None)
            out.append({"name": name, "verdict": NAMES[v], "decided_at_ns": st.decided_at, "peak_buffered": st.peak})
        except Quota:
            out.append({"name": name, "verdict": "RESOURCE_LIMIT", "quota": quota})
    return out


# ---------------------------------------------------------------- command line

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--mode", choices=("host", "qnx"), required=True)
    ap.add_argument("contracts")
    ap.add_argument("--stream", action="store_true", help="online evaluation (decides as early as possible)")
    ap.add_argument("--quota", type=int, help="max buffered segments per contract (stream); exceeding it is RESOURCE_LIMIT")
    ap.add_argument("--json", help="write the result here")
    args = ap.parse_args()
    from analyze_run import StrictError, load_run
    try:
        run = load_run(args.run, args.mode)
        sources = {s.get("name"): int(num) for num, s in run["config"][0].items() if s.get("name")}
        with open(args.contracts, encoding="utf-8") as fh:
            contracts = parse_contracts(fh.read(), sources)
        tr = trace_from_run(run)
        results = evaluate_stream(contracts, tr, args.quota) if args.stream else evaluate_offline(contracts, tr)
    except (OSError, StrictError, ContractError) as exc:
        print(f"cg_contracts: {exc}", file=sys.stderr)
        return 2
    report = {"schema": "chronogate.contracts/1", "run_id": run["server"]["run_id"],
              "receipt_sha256": run["receipt"]["sha256"], "evaluator": "stream" if args.stream else "offline",
              "t0_ns": tr["t0"], "t1_ns": tr["t1"], "contracts": results}
    for r in results:
        print(f"{r['verdict']:<14} {r['name']}")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2, sort_keys=True)
            fh.write("\n")
    verdicts = {r["verdict"] for r in results}
    return 1 if "FAIL" in verdicts else (3 if verdicts - {"PASS"} else 0)


if __name__ == "__main__":
    raise SystemExit(main())
