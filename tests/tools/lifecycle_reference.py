"""V3.3 B5: reference model of the alignment lifecycle for several windows (docs/protocol.md
"Sample lifecycle", "Window evidence and verdict").

The model is the IDEAL monitor: unbounded memory, no retention, no victim selection - every member
sample that has arrived stays a candidate for ever. It shares no code with core/cg_alignment.c and
implements only what the protocol states:

  * a reference opens a window unless its time is <= c (the last closed reference) or equal to an
    open window's reference;
  * a window closes, in this order of precedence, at TIMEOUT (now >= created + timeout), READY (for
    every member, latest member time - max_lateness >= r + tolerance), or FLUSH / DISCONNECT when
    forced; expire() before a batch closes only TIMEOUT windows;
  * the selection of a member is the nearest sample to r among all samples that have arrived (ties:
    earlier time, then lower uncertainty), matched iff the distance is <= tolerance;
  * skew = max - min of the nominal times (reference included); bounds over the intervals
    [t - u, t + u]: lower = max(0, max lo - min hi), upper = max over i != j of (hi_i - lo_j);
    status from the bounds and max_skew.

Claim under test (B5): the window SET and close points of the C core equal the model's, always; and
every C window WITHOUT the LOSS or CONTRACT evidence flag has exactly the model's result. A C window
may differ from the ideal only when it says so.
"""
import random

U64 = 2**64 - 1
STATUS = {"OK": 0, "SKEW_EXCEEDED": 1, "SKEW_UNCERTAIN": 2, "INCOMPLETE": 3, "ABORTED": 4}
REASON = {"READY": 0, "TIMEOUT": 1, "FLUSH": 2, "OVERFLOW": 3, "RESTART": 4, "DISCONNECT": 5}
EVF_LOSS, EVF_CONTRACT, EVF_MERGED, EVF_EARLY_CLOSE = 1, 2, 4, 8


class Model:
    def __init__(self, tau, lat, ref_lat, timeout, max_skew):
        self.tau, self.lat, self.ref_lat = tau, lat, ref_lat
        self.timeout, self.max_skew = timeout, max_skew
        self.samples = [[], []]           # every arrived member sample (t, unc)
        self.latest = [None, None]
        self.pending = []                 # dicts, sorted by reference time
        self.c = None                     # last closed reference
        self.next_id = 1
        self.records = []

    # -- inputs
    def reference(self, t, unc, now):
        if self.c is not None and t <= self.c:
            return
        if any(w["r"] == t for w in self.pending):
            return
        self.pending.append({"id": self.next_id, "r": t, "unc": unc, "created": now})
        self.pending.sort(key=lambda w: w["r"])
        self.next_id += 1

    def member(self, k, t, unc):
        self.samples[k].append((t, unc))
        if self.latest[k] is None or t > self.latest[k]:
            self.latest[k] = t

    # -- time
    def expire(self, now):
        self._close_where(now, lambda w: "TIMEOUT" if now >= w["created"] + self.timeout else None)

    def poll(self, now, force=0):
        def reason(w):
            if now >= w["created"] + self.timeout:
                return "TIMEOUT"
            if all(self.latest[k] is not None and max(self.latest[k] - self.lat[k], 0) >= w["r"] + self.tau[k]
                   for k in (0, 1)):
                return "READY"
            return {0: None, 1: "FLUSH", 2: "DISCONNECT"}[force]
        self._close_where(now, reason)

    def _close_where(self, now, reason_of):
        keep = []
        for w in self.pending:
            reason = reason_of(w)
            if reason is None:
                keep.append(w)
            else:
                self.records.append(self._close(w, reason, now))
        self.pending = keep

    def _close(self, w, reason, now):
        r = w["r"]
        items = [(r, w["unc"])]
        matched = 0
        for k in (0, 1):
            cand = [s for s in self.samples[k] if abs(s[0] - r) <= self.tau[k]]
            if cand:
                items.append(min(cand, key=lambda s: (abs(s[0] - r), s[0], s[1])))
                matched += 1
        rec = {"id": w["id"], "ref": r, "reason": REASON[reason], "closed": now, "matched": matched}
        if matched == 2:
            ts = [t for t, _ in items]
            lo = [max(t - u, 0) for t, u in items]
            hi = [min(t + u, U64) for t, u in items]
            lower = max(max(lo) - min(hi), 0)
            upper = max(hi[i] - lo[j] for i in range(3) for j in range(3) if i != j)
            if lower > self.max_skew:
                status = "SKEW_EXCEEDED"
            elif upper > self.max_skew:
                status = "SKEW_UNCERTAIN"
            else:
                status = "OK"
            rec.update(status=STATUS[status], skew=max(ts) - min(ts), lower=lower, upper=upper, skew_valid=1)
        else:
            rec.update(status=STATUS["INCOMPLETE"], skew=0, lower=0, upper=0, skew_valid=0)
        self.c = r if self.c is None else max(self.c, r)
        return rec


def run_model(case):
    """case: dict with the group parameters and 'batches' = [(now, [ops])] + 'final' = [(now, force)]."""
    m = Model(case["tau"], case["lat"], case["ref_lat"], case["timeout"], case["max_skew"])
    for now, ops in case["batches"]:
        m.expire(now)
        for op in ops:
            if op[0] == "R":
                m.reference(op[1], op[2], now)
            else:
                m.member(op[1] - 1, op[2], op[3])
        m.poll(now)
    for now, force in case["final"]:
        m.poll(now, force)
    return m.records


def trace(case):
    g = case
    lines = ["G %d %d %d %d %d %d %d %d %d %d" % (g["tau"][0], g["tau"][1], g["lat"][0], g["lat"][1], g["ret"][0],
                                                 g["ret"][1], g["ref_lat"], g["timeout"], g["max_skew"], g["reclaim"])]
    for now, ops in g["batches"]:
        lines.append("B %d" % now)
        for op in ops:
            lines.append(" ".join(str(x) for x in op))
        lines.append("P")
    for now, force in g["final"]:
        lines.append("F %d %d" % (now, force))
    lines.append("END")
    return "\n".join(lines) + "\n"


def parse_driver(out):
    """Splits the driver output into per-case (records, stats)."""
    cases, recs = [], []
    stats = None
    for line in out.splitlines():
        p = line.split()
        if not p:
            continue
        if p[0] == "W":
            v = [int(x) for x in p[1:]]
            recs.append({"id": v[0], "ref": v[1], "reason": v[2], "closed": v[3], "status": v[4], "matched": v[5],
                         "skew_valid": v[6], "skew": v[7], "lower": v[8], "upper": v[9], "flags": v[10],
                         "evidence": v[11]})
        elif p[0] == "S":
            v = [int(x) for x in p[1:]]
            stats = {"lost": v[0:4], "merges": v[4], "ref_contract": v[5], "pending_overflow": v[6]}
        elif p[0] == "END":
            cases.append((recs, stats))
            recs, stats = [], None
    return cases


RESULT_KEYS = ("status", "matched", "skew_valid", "skew", "lower", "upper")
SHAPE_KEYS = ("id", "ref", "reason", "closed")


def compare(c_recs, m_recs):
    """Returns (problems, stats). problems is empty iff the claim holds for this case."""
    problems = []
    st = {"windows": len(c_recs), "unflagged_equal": 0, "flagged": 0, "flagged_differs": 0}
    if [tuple(r[k] for k in SHAPE_KEYS) for r in c_recs] != [tuple(r[k] for k in SHAPE_KEYS) for r in m_recs]:
        # same windows, same close reason and receive time, in the same emission order
        problems.append("window set or close points differ: C %s / model %s" % (
            [tuple(r[k] for k in SHAPE_KEYS) for r in c_recs][:6], [tuple(r[k] for k in SHAPE_KEYS) for r in m_recs][:6]))
        return problems, st
    for c, m in zip(c_recs, m_recs):
        same = all(c[k] == m[k] for k in RESULT_KEYS)
        if c["flags"] & (EVF_LOSS | EVF_CONTRACT):
            st["flagged"] += 1
            st["flagged_differs"] += not same
        elif same:
            st["unflagged_equal"] += 1
        else:
            problems.append("window %d (ref %d): no LOSS/CONTRACT flag but C %s != ideal %s" % (
                c["id"], c["ref"], {k: c[k] for k in RESULT_KEYS + ("flags",)}, {k: m[k] for k in RESULT_KEYS}))
    return problems, st


def random_case(rng, profile):
    """Generates one case. Profiles: 'late' (out-of-order delivery, long lateness), 'retention' (short
    retention), 'capacity' (dense member, > 256 buffered), 'contract' (late references under buffer
    pressure), 'n32' (late member samples between two windows, the shape of defect N32-01)."""
    tau = [rng.randint(2, 30), rng.randint(2, 40)]
    lat = [rng.randint(0, 40), rng.randint(0, 40)]
    ret = [10**12, 10**12]
    ref_lat = rng.choice([0, 0, rng.randint(1, 60)])
    timeout = rng.randint(60, 400)
    max_skew = rng.randint(2, 40)
    horizon = 1200
    periods = [rng.randint(3, 15), rng.randint(5, 30), rng.randint(20, 70)]   # member 1, member 2, reference
    delays = [rng.randint(0, 40), rng.randint(0, 40), rng.randint(0, 40)]
    late_p = 0.15
    if profile == "retention":
        ret = [rng.randint(20, 120), rng.randint(20, 160)]
    elif profile == "capacity":
        periods[0] = 1
        horizon = 900
        timeout = rng.randint(300, 900)
        lat[0] = rng.randint(200, 600)      # watermark held back: many samples stay needed
    elif profile == "contract":
        ref_lat = rng.randint(0, 20)        # late references break their contract ...
        late_p = 0.3
        periods[0] = 1                      # ... while a dense member fills the buffer with spare samples
        horizon = 900
        timeout = rng.randint(300, 900)
        lat[0] = rng.randint(100, 400)
    elif profile == "n32":
        # N32-01 shape: references delayed behind the members, a sparse member whose samples
        # sometimes arrive after the previous window closed but before the reference they belong to
        periods[2] = rng.randint(20, 50)
        periods[1] = rng.randint(periods[2] // 2, periods[2])
        tau[1] = rng.randint(periods[2] // 2, periods[2])
        delays = [0, rng.randint(0, 10), rng.randint(60, 160)]
        late_p = 0.0
    frames = []
    for src, period in ((1, periods[0]), (2, periods[1]), (3, periods[2])):
        t = rng.randint(0, period)
        while t < horizon:
            arr = t + delays[src - 1] + rng.randint(0, 8)
            if profile == "n32" and src == 2 and rng.random() < 0.35:
                arr += rng.randint(20, 200)
            if rng.random() < late_p:
                arr += rng.randint(0, 150)
            unc = rng.choice([0, 0, 0, 1, 2, 5])
            frames.append((arr, src, t, unc))
            t += period + (rng.randint(0, period // 2) if period > 2 else 0)
    frames.sort()
    batches = []
    i = 0
    while i < len(frames):
        n = rng.randint(1, 8)
        chunk = frames[i:i + n]
        i += n
        now = max(f[0] for f in chunk) + 1000      # receive times > every capture time in the batch
        ops = [("R", f[2], f[3]) if f[1] == 3 else ("M", f[1], f[2], f[3]) for f in chunk]
        if batches and now <= batches[-1][0]:
            now = batches[-1][0] + 1
        batches.append((now, ops))
    end = batches[-1][0] if batches else 0
    final = [(end + 1, 0), (end + 2, rng.choice([1, 1, 2]))]
    return {"tau": tau, "lat": lat, "ret": ret, "ref_lat": ref_lat, "timeout": timeout, "max_skew": max_skew,
            "reclaim": rng.randint(0, 1), "batches": batches, "final": final, "profile": profile}
