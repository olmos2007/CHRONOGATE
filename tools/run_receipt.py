#!/usr/bin/env python3
"""Write or check the final receipt of a sealed run (S-08).

The receipt binds the exact manifest bytes, the run ID, the summary schemas and statuses, and
the supervisor record (run_status.txt, with its own digest and exit codes) as they were read in
one strict validation. It is a consistency receipt, not a signature: it detects later changes
only if the receipt itself is kept where the run directory's writer cannot replace it.

Design:
  * no cycle: the receipt is kept outside the run directory, so the manifest never covers it
    and the receipt covers the manifest;
  * no TOCTOU: every digest is of the bytes the validator parsed, never of a second read;
  * atomic publication: complete bytes are written and fsynced to a temporary file in the
    target directory, then hard-linked into place, which fails if a receipt already exists.

  run_receipt.py RUN --mode host|qnx --write  PATH   publish once (never overwritten)
  run_receipt.py RUN --mode host|qnx --verify PATH   re-validate RUN and compare
"""
import argparse
import json
import os
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analyze_run import RECEIPT_SCHEMA, StrictError, load_json_blob, load_run  # noqa: E402

MAX_RECEIPT_BYTES = 65536


def publish(target, receipt):
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        staged = Path(tmp) / "receipt"
        with staged.open("w", encoding="utf-8") as stream:
            json.dump(receipt, stream, sort_keys=True, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.link(staged, target)  # FileExistsError if a receipt is already there
    if os.name == "nt":
        # Windows cannot open a directory to fsync it (EACCES); the receipt's bytes are already
        # fsynced and NTFS journals the new directory entry. Found when sealing the first QNX runs.
        return
    dfd = os.open(target.parent, os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("run", type=Path)
    parser.add_argument("--mode", choices=("host", "qnx"), required=True)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--write", type=Path)
    action.add_argument("--verify", type=Path)
    args = parser.parse_args()
    try:
        root = args.run.resolve(strict=True)
        requested = args.write or args.verify
        if requested.is_symlink():
            raise StrictError("receipt path must not be a symbolic link")
        target = requested.resolve()
        if root == target or root in target.parents:
            raise StrictError("keep the receipt outside the run directory (the manifest cannot cover it)")
        receipt = load_run(str(root), args.mode)["receipt"]
        if args.mode == "qnx" and receipt["execution"] != "COMPLETE":
            raise StrictError(f"a final QNX receipt needs a COMPLETE supervisor record, not {receipt['execution']}")
        if args.verify:
            with target.open("rb") as stream:
                raw = stream.read(MAX_RECEIPT_BYTES + 1)
            if len(raw) > MAX_RECEIPT_BYTES:
                raise StrictError("receipt exceeds its size limit")
            observed = load_json_blob("receipt", raw)
            if observed.get("schema") != RECEIPT_SCHEMA:
                raise StrictError(f"receipt schema is {observed.get('schema')!r}, not {RECEIPT_SCHEMA}")
            if observed != receipt:
                diff = sorted(k for k in set(observed) | set(receipt) if observed.get(k) != receipt.get(k))
                raise StrictError("receipt differs from the evidence validated now: " + ", ".join(diff[:6]))
        else:
            publish(target, receipt)
        print("CONSISTENT", receipt["run_id"], receipt["terminal_status"], receipt["sha256"])
        return 0
    except FileExistsError:
        print("Receipt rejected: a receipt already exists there; it is never replaced")
        return 2
    except (OSError, ValueError, StrictError) as exc:
        print("Receipt rejected:", exc)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
