#!/usr/bin/env python3
"""V3.3 stage F3: signed receipts and trust statuses.

    test_receipt_sign.py SIM RUNCHECK WORK

Fixed in advance: a trusted Ed25519 signature is SIGNED_VALID (also re-validating the run); an
edited receipt, a signature moved to another receipt or a corrupted signature is SIGNED_INVALID;
another key is KEY_UNTRUSTED; no file is UNSIGNED; an ML-DSA signature without a backend is
ALG_UNSUPPORTED; a run changed after signing is RECEIPT_MISMATCH; keys and signatures are never
overwritten; the private key file is mode 0600. Exit 77 without the 'cryptography' package.
"""
import json
import os
import shutil
import stat
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = [sys.executable, os.path.join(ROOT, "tools", "receipt_sign.py")]
RECEIPT = [sys.executable, os.path.join(ROOT, "tools", "run_receipt.py")]
try:
    import cryptography  # noqa: F401
except ImportError:
    print("SKIP: the 'cryptography' package is not installed")
    sys.exit(77)
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail)[:2000])


def call(*args):
    p = subprocess.run(list(args), capture_output=True, text=True)
    return p.returncode, (p.stdout + p.stderr).strip()


shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
run = os.path.join(WORK, "run")
subprocess.run([SIM, "-c", os.path.join(ROOT, "config", "normal.conf"), "-o", run, "-r", "signed"], capture_output=True)
subprocess.run([CHECK, run, "--host"], capture_output=True)
rc_path = os.path.join(WORK, "receipt.json")
expect(call(*RECEIPT, run, "--mode", "host", "--write", rc_path)[0] == 0, "receipt written")
for k in ("k1", "k2"):
    expect(call(*TOOL, "keygen", os.path.join(WORK, k))[0] == 0, f"key pair {k}")
expect(stat.S_IMODE(os.stat(os.path.join(WORK, "k1", "private.pem")).st_mode) == 0o600, "private key mode 0600")
rc, out = call(*TOOL, "keygen", os.path.join(WORK, "k1"))
expect(rc == 2 and "never replaced" in out, "an existing key is never replaced", out)
trusted = os.path.join(WORK, "trusted.json")
json.dump({"keys": [json.load(open(os.path.join(WORK, "k1", "public.json")))]}, open(trusted, "w"))

rc, out = call(*TOOL, "verify", rc_path, "--trusted", trusted)
expect(rc == 3 and out.startswith("UNSIGNED"), "no signature: UNSIGNED", out)
expect(call(*TOOL, "sign", rc_path, "--key", os.path.join(WORK, "k1", "private.pem"))[0] == 0, "signed with k1")
rc, out = call(*TOOL, "verify", rc_path, "--trusted", trusted)
expect(rc == 0 and out.startswith("SIGNED_VALID"), "trusted key: SIGNED_VALID", out)
rc, out = call(*TOOL, "verify", rc_path, "--trusted", trusted, "--run", run, "--mode", "host")
expect(rc == 0 and out.startswith("SIGNED_VALID"), "and the run still validates to this receipt", out)
rc, out = call(*TOOL, "sign", rc_path, "--key", os.path.join(WORK, "k1", "private.pem"))
expect(rc == 2, "an existing signature is never replaced", out)

# formatting does not matter, every field does
doc = json.load(open(rc_path))
pretty = os.path.join(WORK, "pretty.json")
json.dump(doc, open(pretty, "w"), indent=8)
shutil.copy(rc_path + ".sig.json", pretty + ".sig.json")
rc, out = call(*TOOL, "verify", pretty, "--trusted", trusted)
expect(rc == 0, "re-formatted receipt: still SIGNED_VALID", out)
edited = os.path.join(WORK, "edited.json")
json.dump(dict(doc, terminal_status="COMPLETE"), open(edited, "w"))
shutil.copy(rc_path + ".sig.json", edited + ".sig.json")
rc, out = call(*TOOL, "verify", edited, "--trusted", trusted)
expect(rc == 2 and out.startswith("SIGNED_INVALID"), "edited receipt: SIGNED_INVALID", out)
sig = json.load(open(rc_path + ".sig.json"))
forged = os.path.join(WORK, "forged.json")
shutil.copy(edited, forged)
s2 = dict(sig, receipt_sha256=__import__("hashlib").sha256(json.dumps(json.load(open(edited)), sort_keys=True, separators=(",", ":")).encode()).hexdigest())
json.dump(s2, open(forged + ".sig.json", "w"))
rc, out = call(*TOOL, "verify", forged, "--trusted", trusted)
expect(rc == 2 and "does not verify" in out, "digest rewritten to match an edited receipt: SIGNED_INVALID", out)
corrupt = os.path.join(WORK, "corrupt.json")
shutil.copy(rc_path, corrupt)
b = bytearray(__import__("base64").b64decode(sig["signature"]))
b[0] ^= 1
json.dump(dict(sig, signature=__import__("base64").b64encode(bytes(b)).decode()), open(corrupt + ".sig.json", "w"))
rc, out = call(*TOOL, "verify", corrupt, "--trusted", trusted)
expect(rc == 2 and out.startswith("SIGNED_INVALID"), "one flipped signature bit: SIGNED_INVALID", out)
other = os.path.join(WORK, "other.json")
shutil.copy(rc_path, other)
call(*TOOL, "sign", other, "--key", os.path.join(WORK, "k2", "private.pem"))
rc, out = call(*TOOL, "verify", other, "--trusted", trusted)
expect(rc == 3 and out.startswith("KEY_UNTRUSTED"), "valid signature by an untrusted key: KEY_UNTRUSTED", out)
pq = os.path.join(WORK, "pq.json")
shutil.copy(rc_path, pq)
json.dump(dict(sig, alg="ML-DSA-65"), open(pq + ".sig.json", "w"))
rc, out = call(*TOOL, "verify", pq, "--trusted", trusted)
try:
    import oqs  # noqa: F401
    expect(rc == 2, "ML-DSA with a backend: the Ed25519 bytes do not verify", out)
except ImportError:
    expect(rc == 3 and out.startswith("ALG_UNSUPPORTED"), "ML-DSA without a backend: ALG_UNSUPPORTED", out)

# the run changes after signing
with open(os.path.join(run, "events.csv"), "ab") as fh:
    fh.write(b"x")
rc, out = call(*TOOL, "verify", rc_path, "--trusted", trusted, "--run", run, "--mode", "host")
expect(rc == 2 and out.startswith("RECEIPT_MISMATCH"), "run changed after signing: RECEIPT_MISMATCH", out)

print(f"{failures} failure(s)")
sys.exit(1 if failures else 0)
