"""Check this folder against the manifest it was delivered with (SHA256SUMS.txt, 2026-12-15).

Every delivered file is byte-identical here, or deliberately changed (CHANGED), or deliberately left out
(LEFT_OUT). Nothing else is present apart from the integration files (ADDED). INTEGRATION.md explains each
entry. Standard library only, so it runs without NumPy.
"""
import hashlib
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]

CHANGED = {
    "tools/avionics_sim.py": "imports analyze_run and arbiter_client from the repository's tools/",
    "field/validate_fdr.py": "says how to regenerate the recorder extract when it is absent",
    "field/additional/holdout.py": "says how to regenerate the hold-out extract when it is absent",
    "run_live.py": "keeps the recorded field results when the extracts are absent",
    "tests/tools/test_live.py": "skips without NumPy, as test_lab.py does",
}
LEFT_OUT = {
    "native/build/twin_source": "QNX binary built with the non-commercial SDP: native/build.sh rebuilds it",
    "field/engine1.csv": "flight-recorder extract: field/validate_fdr.py --extract regenerates it",
    "field/engine2.csv": "flight-recorder extract: field/validate_fdr.py --extract regenerates it",
    "field/additional/late1.csv": "flight-recorder extract: field/additional/holdout.py --extract regenerates it",
    "field/additional/late2.csv": "flight-recorder extract: field/additional/holdout.py --extract regenerates it",
    "tools/analyze_run.py": "the repository's tools/analyze_run.py is used instead",
    "tools/arbiter_client.py": "the repository's tools/arbiter_client.py is used instead",
}
SHARED = ("tools/analyze_run.py", "tools/arbiter_client.py")
ADDED = {"SHA256SUMS.txt", "INTEGRATION.md", "integration_check.py", ".gitattributes", ".gitignore",
         "tests/tools/test_six_repro.py"}


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def same_text(path, digest):
    """The delivered copies of the shared tools have CRLF line endings: compare with either ending."""
    data = path.read_bytes().replace(b"\r\n", b"\n")
    return digest in (hashlib.sha256(data).hexdigest(), hashlib.sha256(data.replace(b"\n", b"\r\n")).hexdigest())


def main():
    manifest = {}
    for line in (HERE / "SHA256SUMS.txt").read_text(encoding="utf-8").splitlines():
        if line.strip():
            digest, name = line.split(maxsplit=1)
            manifest[name.lstrip("*")] = digest
    problems = []
    for name in sorted(set(CHANGED) | set(LEFT_OUT)):
        if name not in manifest:
            problems.append(f"{name}: listed in integration_check.py but not in the delivered manifest")
    identical = changed = left_out = 0
    for name, digest in sorted(manifest.items()):
        path = HERE / name
        if name in SHARED:
            left_out += 1
            same = same_text(REPO / name, digest)
            print(f"note: the repository's {name} {'has the delivered content (line endings aside)' if same else 'DIFFERS from the delivered copy: the recorded results used the delivered one'}")
        elif name in LEFT_OUT:
            left_out += 1
            if path.exists() and sha256(path) != digest:
                problems.append(f"{name}: present (git-ignored) but not the delivered bytes")
        elif not path.exists():
            problems.append(f"{name}: missing")
        elif name in CHANGED:
            changed += 1
            if sha256(path) == digest:
                problems.append(f"{name}: listed as changed but identical to the delivery")
        elif sha256(path) == digest:
            identical += 1
        else:
            problems.append(f"{name}: differs from the delivery")
    for path in sorted(HERE.rglob("*")):
        rel = path.relative_to(HERE).as_posix()
        if (path.is_file() and "__pycache__" not in path.parts and rel not in manifest
                and rel not in ADDED and not rel.startswith("native/build/")):
            problems.append(f"{rel}: not part of the delivery")
    print(f"delivered manifest: {len(manifest)} files; identical {identical}, changed {changed}, "
          f"left out {left_out}; integration files {len(ADDED)}")
    for p in problems:
        print("FAIL", p)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
