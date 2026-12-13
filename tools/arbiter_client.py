#!/usr/bin/env python3
"""Lock-step client of the arbiter process (cg_arbiter_host): one request line out, one decision line
back, per control frame. Used by the avionics scenarios and by the formal/differential test.

Request (see arbiter/cg_arbiter_host.c):
    t_ns,cmd_seq,cmd_t_ns,nz_g,p_dps,throttle,A_verdict,A_t_ns,A_alpha_deg,A_bank_deg,A_ias_mps,B_...
Response:
    frame,decision,mode,lane,nz_mg,p_mdps,thr_pm,reasons_hex,reasons
"""
import math
import subprocess
import sys


def fmt_float(x):
    """repr() round-trips through strtod exactly; None means an empty (missing) field."""
    if x is None:
        return ""
    if isinstance(x, float) and math.isnan(x):
        return "nan"
    if isinstance(x, float) and math.isinf(x):
        return "inf" if x > 0 else "-inf"
    return repr(float(x))


def format_request(t_ns, seq, cmd_t_ns, nz_g, p_dps, thr, lanes):
    """lanes: two tuples (verdict_name, verdict_t_ns or None, alpha_deg, bank_deg, ias_mps)."""
    parts = [str(int(t_ns)), str(int(seq)), str(int(cmd_t_ns)), fmt_float(nz_g), fmt_float(p_dps), fmt_float(thr)]
    for verdict, vt, alpha, bank, ias in lanes:
        parts += [verdict, "" if vt is None else str(int(vt)), fmt_float(alpha), fmt_float(bank), fmt_float(ias)]
    return ",".join(parts)


def parse_response(line):
    f = line.rstrip("\n").split(",")
    if len(f) != 9:
        raise ValueError(f"bad arbiter response: {line!r}")
    return {"frame": int(f[0]), "decision": f[1], "mode": f[2], "lane": int(f[3]), "nz_mg": int(f[4]),
            "p_mdps": int(f[5]), "thr_pm": int(f[6]), "reasons_hex": int(f[7], 16), "reasons": f[8]}


class ArbiterProcess:
    def __init__(self, binary, config, summary=None):
        cmd = [binary, "-c", config]
        if binary.endswith(".py"):           # a stand-in such as tools/arbiter_over_ssh.py
            cmd.insert(0, sys.executable)
        if summary:
            cmd += ["--summary", summary]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     text=True, bufsize=1)

    def raw(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        resp = self.proc.stdout.readline()
        if not resp:
            raise RuntimeError("arbiter process ended: " + self.proc.stderr.read())
        return parse_response(resp)

    def step(self, *args):
        return self.raw(format_request(*args))

    def close(self):
        self.proc.stdin.close()
        rest = self.proc.stdout.read()
        err = self.proc.stderr.read()
        rc = self.proc.wait()
        if rest.strip():
            raise RuntimeError(f"unexpected arbiter output after the last request: {rest!r}")
        return rc, err
