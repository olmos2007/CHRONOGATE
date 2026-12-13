#!/usr/bin/env python3
"""Signatures for final receipts (V3.3 stage F3). Outside the monitor core: the core and the
validators never need a key; signing is a separate, optional step.

    receipt_sign.py keygen KEYDIR                       Ed25519 key pair (private key mode 0600)
    receipt_sign.py sign RECEIPT --key KEYDIR/private.pem [--out SIG]
    receipt_sign.py verify RECEIPT [--sig SIG] --trusted TRUSTED.json [--run RUN --mode host|qnx]

The signature covers the receipt's canonical JSON (sorted keys, no spaces), so formatting does not
matter and every field does. A detached `chronogate.receipt_signature/1` file names the algorithm,
the key id (SHA-256 of the raw public key), the receipt digest and the signature (base64).
TRUSTED.json lists trusted keys: {"keys": [{"key_id": ..., "alg": "Ed25519", "public": base64}]}.

Trust status (exit code):
  SIGNED_VALID      0  valid signature by a trusted key (and, with --run, the run still validates
                       to exactly this receipt);
  UNSIGNED          3  no signature file;
  KEY_UNTRUSTED     3  a valid signature by a key that is not trusted;
  ALG_UNSUPPORTED   3  e.g. ML-DSA-65 without a post-quantum backend (python-oqs) installed;
  SIGNED_INVALID    2  the signature or the digest does not match the receipt;
  RECEIPT_MISMATCH  2  with --run: the run no longer validates to this receipt.
A signature proves who signed a receipt, not that the run is physically true.
"""
import argparse
import base64
import hashlib
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

SIG_SCHEMA = "chronogate.receipt_signature/1"
MAX_BYTES = 65536


def canonical(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode()


def read_json(path):
    with open(path, "rb") as fh:
        raw = fh.read(MAX_BYTES + 1)
    if len(raw) > MAX_BYTES:
        raise ValueError(f"{path} exceeds {MAX_BYTES} bytes")
    from analyze_run import load_json_blob
    return load_json_blob(os.path.basename(path), raw)


# ---------------------------------------------------------------- algorithm registry (the interface)

class Ed25519:
    name = "Ed25519"

    @staticmethod
    def available():
        try:
            from cryptography.hazmat.primitives.asymmetric import ed25519  # noqa: F401
            return True
        except ImportError:
            return False

    @staticmethod
    def verify(public_raw, signature, message):
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
        try:
            Ed25519PublicKey.from_public_bytes(public_raw).verify(signature, message)
            return True
        except (InvalidSignature, ValueError):
            return False


class MLDSA65:
    """Post-quantum (FIPS 204). Verified only when a backend (python-oqs) is installed."""
    name = "ML-DSA-65"

    @staticmethod
    def available():
        try:
            import oqs  # noqa: F401
            return True
        except ImportError:
            return False

    @staticmethod
    def verify(public_raw, signature, message):
        import oqs
        with oqs.Signature("ML-DSA-65") as v:
            return bool(v.verify(message, signature, public_raw))


ALGORITHMS = {a.name: a for a in (Ed25519, MLDSA65)}


def key_id(public_raw):
    return hashlib.sha256(public_raw).hexdigest()


def publish(path, data):
    """Complete bytes, fsync, hard link: atomic and never replaces an existing file."""
    d = os.path.dirname(os.path.abspath(path))
    with tempfile.TemporaryDirectory(dir=d) as tmp:
        staged = os.path.join(tmp, "f")
        fd = os.open(staged, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        os.link(staged, path)


# ---------------------------------------------------------------- commands

def keygen(keydir):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    os.makedirs(keydir, exist_ok=True)
    key = Ed25519PrivateKey.generate()
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    pub = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    publish(os.path.join(keydir, "private.pem"), pem)
    entry = {"key_id": key_id(pub), "alg": "Ed25519", "public": base64.b64encode(pub).decode()}
    publish(os.path.join(keydir, "public.json"), (json.dumps(entry, indent=2) + "\n").encode())
    print("KEY", entry["key_id"])
    return 0


def sign(receipt_path, keyfile, out):
    from cryptography.hazmat.primitives import serialization
    receipt = read_json(receipt_path)
    with open(keyfile, "rb") as fh:
        key = serialization.load_pem_private_key(fh.read(), password=None)
    pub = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    message = canonical(receipt)
    doc = {"schema": SIG_SCHEMA, "alg": "Ed25519", "key_id": key_id(pub),
           "receipt_sha256": hashlib.sha256(message).hexdigest(),
           "signature": base64.b64encode(key.sign(message)).decode()}
    publish(out, (json.dumps(doc, indent=2, sort_keys=True) + "\n").encode())
    print("SIGNED", doc["key_id"], doc["receipt_sha256"])
    return 0


def verify(receipt_path, sig_path, trusted_path, run=None, mode=None):
    receipt = read_json(receipt_path)
    message = canonical(receipt)
    if run is not None:
        from analyze_run import StrictError, load_run
        try:
            current = load_run(run, mode)["receipt"]
        except StrictError as exc:
            return "RECEIPT_MISMATCH", f"the run does not validate: {exc}"
        if current != receipt:
            return "RECEIPT_MISMATCH", "the run validates to a different receipt"
    if sig_path is None or not os.path.exists(sig_path):
        return "UNSIGNED", "no signature file"
    sig = read_json(sig_path)
    if sig.get("schema") != SIG_SCHEMA:
        return "SIGNED_INVALID", "unknown signature schema"
    if sig.get("receipt_sha256") != hashlib.sha256(message).hexdigest():
        return "SIGNED_INVALID", "the signature is for another receipt"
    alg = ALGORITHMS.get(sig.get("alg"))
    if alg is None or not alg.available():
        return "ALG_UNSUPPORTED", f"no verifier for {sig.get('alg')!r} installed"
    trusted = {k["key_id"]: k for k in read_json(trusted_path).get("keys", []) if isinstance(k, dict)}
    entry = trusted.get(sig.get("key_id"))
    try:
        signature = base64.b64decode(sig["signature"], validate=True)
    except (KeyError, ValueError):
        return "SIGNED_INVALID", "malformed signature"
    if entry is None:
        return "KEY_UNTRUSTED", f"key {sig.get('key_id')} is not in the trusted list"
    public = base64.b64decode(entry["public"])
    if entry.get("alg") != sig["alg"] or key_id(public) != sig["key_id"]:
        return "SIGNED_INVALID", "trusted key entry does not match"
    if not alg.verify(public, signature, message):
        return "SIGNED_INVALID", "signature does not verify"
    return "SIGNED_VALID", f"{sig['alg']} key {sig['key_id'][:16]}"


EXIT = {"SIGNED_VALID": 0, "UNSIGNED": 3, "KEY_UNTRUSTED": 3, "ALG_UNSUPPORTED": 3, "SIGNED_INVALID": 2, "RECEIPT_MISMATCH": 2}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    k = sub.add_parser("keygen")
    k.add_argument("keydir")
    s = sub.add_parser("sign")
    s.add_argument("receipt")
    s.add_argument("--key", required=True)
    s.add_argument("--out")
    v = sub.add_parser("verify")
    v.add_argument("receipt")
    v.add_argument("--sig")
    v.add_argument("--trusted", required=True)
    v.add_argument("--run")
    v.add_argument("--mode", choices=("host", "qnx"))
    a = ap.parse_args()
    try:
        if a.cmd == "keygen":
            return keygen(a.keydir)
        if a.cmd == "sign":
            return sign(a.receipt, a.key, a.out or a.receipt + ".sig.json")
        if a.run and not a.mode:
            ap.error("--run needs --mode")
        status, why = verify(a.receipt, a.sig if a.sig else a.receipt + ".sig.json", a.trusted, a.run, a.mode)
        print(status, why)
        return EXIT[status]
    except ImportError:
        print("receipt_sign: the 'cryptography' package is needed for Ed25519", file=sys.stderr)
        return 4
    except FileExistsError as exc:
        print(f"receipt_sign: {exc.filename} exists; never replaced", file=sys.stderr)
        return 2
    except (OSError, ValueError) as exc:
        print(f"receipt_sign: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
