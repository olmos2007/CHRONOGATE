# TwinLive in this repository

TwinLive is an engine digital twin that analyses QNX streams live. It was built in a separate workstream in three
stages (TwinReview, TwinLab, TwinLive) on top of main `42b784d` and delivered as a folder on 2026-12-15. It is
kept here as an **experimental research package**:

- It is outside the monitor and outside CTest.
- Claim A9 in [docs/CLAIMS.md](../../docs/CLAIMS.md) rests on its six-source monitor run only: the
  monitor's verdicts and the twin's input. The twin's own analysis stays research.
- The repository's own engine twin is unchanged: `tools/avionics_sim.py`, claim A5 and
  [docs/engine_logging.md](../../docs/engine_logging.md) keep their figures.

The delivered description, in Russian, is [README_RU.md](README_RU.md).

## What differs from the delivery

`python integration_check.py` checks the folder against the manifest the package was delivered with
(`SHA256SUMS.txt`, 158 files). The result is that 146 files are byte-identical, 5 were changed, 7 were left out,
and nothing else was added apart from the integration files (among them `tests/tools/test_six_repro.py`, below). `.gitattributes` keeps every file byte-exact, so
the delivered hashes hold on any checkout.

| Left out | Why |
|---|---|
| `native/build/twin_source` | QNX binary built with a non-commercial SDP licence. Binaries from it are never committed; `native/build.sh` rebuilds it. The rebuild is bit-identical to the delivered binary ([evidence](../../docs/qnx_evidence/2026-12-15_twinlive/README.md)) |
| `field/engine1.csv`, `field/engine2.csv`, `field/additional/late1.csv`, `field/additional/late2.csv` | flight-recorder extracts (NTSB DCA22WA102, an accident-investigation record) taken from a third-party mirror of FOIA material that gives no licence for redistributing the data. The scripts, the method and the derived results (`field/*.json`) are kept. `--extract FILE` regenerates the extracts from the original CSV and checks their SHA-256 before it writes them; the CSV is named in [field/README_RU.md](field/README_RU.md) |
| `tools/analyze_run.py`, `tools/arbiter_client.py` | the delivered copies are the repository's files with CRLF line endings. The repository's `tools/` copies are used, so there is only one of each |

| Changed | How |
|---|---|
| `tools/avionics_sim.py` | adds the repository's `tools/` to the import path (for `analyze_run`, `arbiter_client`) |
| `field/validate_fdr.py`, `field/additional/holdout.py` | if an extract is absent, they explain how to regenerate it instead of failing on a missing file |
| `run_live.py` | without the extracts, keeps the recorded field results instead of recomputing them |
| `tests/tools/test_live.py` | skips without NumPy, as `test_lab.py` already did |

## What was checked here

| Check | Result |
|---|---|
| unit tests, Python 3.14 without NumPy (Windows) | 62 tests (61 delivered + `test_six_repro`), 29 run, 33 skipped, OK |
| unit tests with NumPy | CI step "TwinLive research package", all 62 |
| QNX generator `native/twin_source.c` built with qcc (SDP 8.0) | no warnings; binary SHA-256 equal to the delivered one |
| its 12 streams on our QNX 8.0 VM (`native/collect.sh`) | 12 of 12 CSV byte-identical to `example/qnx_live`; `verify_native.py --strict` OK |
| six-source CHRONOGATE run (`native/six.conf`) repeated on QNX with the monitor of main `120a47d` | COMPLETE, VERIFIED, 2,401 frames, **396 PASS / 5 INDETERMINATE**; every one of the 401 window verdicts is the delivered one |
| the twin's input from that run (`tools/six_replay.join` with the three value cases) | byte-identical to the delivered `results/six_<case>.csv`: the same 396 windows with every member checked, the same 5 withheld (300-304, source 6 dropped). `test_six_repro` checks it in CI. This is claim A9 in `docs/CLAIMS.md` |
| twin on the delivered QNX record `example/twintarget`, this package against the repository's `tools/avionics_sim.py` | first alarm the same (44.65 s, onset 40 s, no false alarm). Two-channel confirmation 0.25 s later in this package: PASS-gated 44.95 s against 44.70 s, latest-value 44.90 s against 44.65 s. The package checks its calibration against a reference, which the repository's twin does not |

QNX details are in [docs/qnx_evidence/2026-12-15_twinlive](../../docs/qnx_evidence/2026-12-15_twinlive/README.md).

## Limits (from the delivery, not re-examined here)

- The plant, the faults and the six-source values are synthetic.
- The flight-recorder fragment is one cruise segment of one aircraft:
  - native rate 1 Hz;
  - no fault labels;
  - it measures neither diagnostic accuracy nor engine health, and says nothing about the accident.
- The one-second forecast correction did not pass its own selection rule.
- The Python analysis ran on the host, fed over SSH from the QNX guest, not inside QNX.

## Running it

```sh
cd research/twinlive
python integration_check.py                                # delivery manifest, no NumPy needed
python native/verify_native.py example/qnx_live --strict   # the recorded QNX streams
python -m unittest discover -s tests/tools -v              # 62 tests (NumPy for 33 of them)
python run_live.py                                         # needs NumPy; rewrites results/
```

On QNX, with the SDP environment loaded:

```sh
sh native/build.sh                                         # host side
sh native/collect.sh runs ./build/twin_source              # on the target, into a new directory
```

The six-source run uses the repository's runner:

```sh
MONITOR_ARGS='--coalesce-log --profile' sh scripts/run_qnx.sh six six.conf
```

CI (`chronogate.yml`, step "TwinLive research package") runs, in order:

- the manifest check;
- the strict verifier on the QNX record;
- all 62 tests with NumPy;
- a Linux build of `twin_source.c` with `-Werror`;
- its 12 streams through the strict verifier;
- a comparison of those streams with the QNX record, which is printed and not required to match.
