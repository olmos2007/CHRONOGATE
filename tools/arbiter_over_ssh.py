#!/usr/bin/env python3
"""Stand-in for cg_arbiter_host that runs the target's own build of it over ssh (QNX target or QEMU).

    avionics_sim.py autopilot RUN --mode qnx --arbiter tools/arbiter_over_ssh.py \
        --arbiter-config /data/cg/arb/arbiter.conf -o autopilot.json

It is called like the arbiter process (BIN -c CONF [--summary PATH]) and keeps its lock-step protocol: one
request line in, one decision line out. CONF is a path on the target. The summary is written on the target
and copied back to PATH when the process ends. Carriage returns are removed before forwarding, so a Windows
host can drive it too.

Environment: CG_SSH_TARGET (ssh destination, default "qnx"), CG_SSH_CONFIG (ssh -F file, optional),
CG_REMOTE_ARBITER (default /data/cg/arb/cg_arbiter_host), CG_REMOTE_DIR (default /tmp/cg_arbiter_remote).
"""
import os
import shlex
import subprocess
import sys


def ssh_base(tool):
    cmd = [tool]
    if os.environ.get("CG_SSH_CONFIG"):
        cmd += ["-F", os.environ["CG_SSH_CONFIG"]]
    return cmd


def main(argv):
    conf, summary = None, None
    i = 0
    while i < len(argv):
        if argv[i] == "-c" and i + 1 < len(argv):
            conf = argv[i + 1]
            i += 2
        elif argv[i] == "--summary" and i + 1 < len(argv):
            summary = argv[i + 1]
            i += 2
        else:
            sys.stderr.write(f"arbiter_over_ssh: unexpected argument {argv[i]!r}\n")
            return 2
    if conf is None:
        sys.stderr.write("arbiter_over_ssh: -c CONF (a path on the target) is required\n")
        return 2
    target = os.environ.get("CG_SSH_TARGET", "qnx")
    binary = os.environ.get("CG_REMOTE_ARBITER", "/data/cg/arb/cg_arbiter_host")
    rdir = os.environ.get("CG_REMOTE_DIR", "/tmp/cg_arbiter_remote")
    remote = f"mkdir -p {shlex.quote(rdir)} && exec {shlex.quote(binary)} -c {shlex.quote(conf)}"
    rsum = None
    if summary:
        rsum = f"{rdir}/{os.path.basename(summary)}"
        remote += f" --summary {shlex.quote(rsum)}"
    p = subprocess.Popen(ssh_base("ssh") + [target, remote], stdin=subprocess.PIPE, stdout=sys.stdout.buffer,
                         stderr=sys.stderr.buffer, bufsize=0)
    for line in iter(sys.stdin.buffer.readline, b""):
        p.stdin.write(line.replace(b"\r", b""))
        p.stdin.flush()
    p.stdin.close()
    rc = p.wait()
    if rsum:
        r = subprocess.run(ssh_base("scp") + [f"{target}:{rsum}", summary], stdout=subprocess.DEVNULL,
                           stderr=subprocess.PIPE)
        if r.returncode != 0:
            sys.stderr.write("arbiter_over_ssh: could not copy the summary back: "
                             + r.stderr.decode(errors="replace"))
            return rc or 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
