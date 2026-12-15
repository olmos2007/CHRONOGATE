# Release evidence: every claim, the commit, the platform, the command and the artefact

This page binds the main claims of the submission to the exact source revision, the platform they were obtained on, the command that reproduces them and the file that records the result. It separates three kinds of evidence:

- **current**: obtained from the release revision (or a revision whose C sources are byte-identical to it, said so in the row);
- **recorded**: obtained from an earlier revision and kept for traceability; it is evidence for the design, not for the current binary;
- **recorded, not bound**: a figure written in a document without an evidence directory or a revision; to be re-run before it is relied on.

Release revision: the head of `main` after this page is merged. The C sources (`core/`, `include/`, `qnx/`, `arbiter/`, `replay/`, `simulator/`, `tools/cg_runcheck.c`) are identical to `42b784d`; the release adds `scripts/jury_demo.sh`, documentation and this evidence.

Platforms:
- **Linux CI**: GitHub Actions, ubuntu-24.04 (`.github/workflows/chronogate.yml`, `dual.yml`).
- **QEMU**: QNX 8.0 x86_64 (`QNX chronogate 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`) in QEMU 11.1 with **software emulation (TCG)**, 2 vCPUs, 1 GiB, on a Windows 11 PC; QNX SDP 8.0.6, `qcc -Vgcc_ntox86_64` (GCC 12.2.0). Functional results only: no timing figure from it is a QNX real-time figure.
- No hardware, no ARM64 execution, no QEMU with hardware acceleration: see "Not available" at the end.

## Current evidence (2026-12-15)

| # | Claim | Platform | Revision | Command | Artefact | Result | Limitation |
|---|---|---|---|---|---|---|---|
| E1 | The QNX build of the monitor, client, tools, 22 unit tests and the arbiter compiles cleanly | SDP 8.0.6 | `931e79b` (C identical to `42b784d`) | `make -C qnx clean all tests && make -C qnx/cg_arbiter clean all tests` | [`build.log`](qnx_evidence/2026-12-15_release_pass/build.log) | 0 errors, 0 warnings | x86_64 only; `gcc_ntoaarch64le` not built in this pass |
| E2 | Every unit test passes on QNX | QEMU | `931e79b` | `sh scripts/run_unit_qnx.sh` on the target | [`unit/summary.txt`](qnx_evidence/2026-12-15_release_pass/unit/summary.txt) | **22 of 22** exit 0 | emulator; the guest clock in `date_utc` is behind real time |
| E3 | The arbiter's resource manager answers exactly like the line process and the independent reference model | QEMU + host check | `931e79b` | `test_arbiter`; `target_check.sh`; `tests/tools/test_arbiter_formal.py check expected.csv rm.out` | [`arbiter/`](qnx_evidence/2026-12-15_release_pass/arbiter/), [`target_pass.log`](qnx_evidence/2026-12-15_release_pass/target_pass.log) | `test_arbiter` **317 of 317**; 30,001 frames, RM and line process identical, **0 mismatches** against the model | no timing claim; the demo driver passes verdicts in the request (the arbiter does not read the monitor) |
| E4 | One command builds for QNX, deploys, runs a scenario over native message passing, seals it on the target, writes and verifies the receipt and checks the expected verdicts | QEMU + host | `bfb3cb8` (C identical to `42b784d`; in each `provenance.json`) | `scripts/jury_demo.sh --mode qnx --scenario <name>` | [`jury/`](qnx_evidence/2026-12-15_release_pass/jury/) (`<name>.jury.log`, `<name>/receipt.json`, `provenance.json`, `run/`) | `normal` 100/0/0, `clock_offset` 80/20/0, `lost_candidate` 80/0/17, `distributed_nodes` 119/0/41, `microgrid` 70/10/40, `vibration` 47/0/3 (PASS/FAIL/INDETERMINATE); all six COMPLETE and receipts CONSISTENT; every selected window as expected; see E5 for the two timing-dependent counts | emulator; synthetic scenarios; the faults are injected by the replay client |
| E5 | Timing-dependent counts under emulation are reported, not hidden | QEMU | as E4 | as E4 | `vibration.jury.log`, `distributed_nodes.jury.log` | `vibration`: `AGE_EXCEEDED` 17,188 against 128 on the host (37,810 in an earlier run the same day: the emulator cannot deliver 37,810 frames/s in time; every window verdict still matches) → the script exits 1 with DIFFERS. `distributed_nodes`: AS EXPECTED in this pass; its `WINDOW_ABORTED` count was 6 instead of 5 in some earlier passes, depending on when a node's restart arrives | a faithful `vibration` run needs hardware or an accelerated emulator |
| E6 | A changed run file is detected | host (Windows, Python 3.14) | as E4 | `tools/run_receipt.py RUN --mode qnx --verify receipt.json` after changing one byte of `windows.csv` | codelab step 5 | `Receipt rejected: windows.csv: SHA-256 differs from the manifest`, exit 2 | integrity, not authenticity: whoever can replace the receipt can replace the run; Ed25519 signing is optional (`docs/run_artifacts.md`) |
| E8 | With `--async-log`, a log writer blocked in I/O cannot hang the monitor: every wait for it is bounded (`--log-wait-budget`, default 10 s) and the run ends INCOMPLETE with stop reason `log_timeout` (CG-104) | QEMU | `90ac00b` | `sh tests/qnx/log_hang.sh 500ms` on the target; unit test `async_log` | [`qnx_evidence/2026-12-15_log_budget/`](qnx_evidence/2026-12-15_log_budget/) | before: the monitor never ended (killed at 60 s, no summary); after: ended in 7 s, INCOMPLETE, `log_timeout`; 22/22 unit tests; async and coalesced runs still COMPLETE (longest drain 178 ms) | the synchronous default is not bounded by this; the budget is a parameter, not a measured deadline |
| E9 | A run whose producer or monitor is killed or frozen mid-run is never reported COMPLETE, ends inside the supervisor's limits and leaves no process behind (CG-101, first part) | QEMU | binaries `68149533`, supervisor of this change | `sh tests/qnx/fault_campaign.sh 10`; `tests/qnx/fault_oracle.py` | [`qnx_evidence/2026-12-15_fault_campaign/`](qnx_evidence/2026-12-15_fault_campaign/), [fault_campaign.md](fault_campaign.md) | 50 runs (5 cases × 10): oracle 50 PASS, 0 FAIL, 0 INVALID; T26 confirmed (a REPLY-blocked client survives SIGKILL until the monitor goes) | 10, not 30, repetitions; process faults only (no timer, disk, ring, clock or priority faults); emulator |
| E10 | CHRONOGATE against four baselines B0–B3 on 1,000 corpus windows with hidden truth (CG-201, reduced) | QEMU + HOST | `eb35014` | `benchmarks/temporal_baselines/bench.py` | [`qnx_evidence/2026-12-15_temporal_baselines/`](qnx_evidence/2026-12-15_temporal_baselines/), [README](../benchmarks/temporal_baselines/README.md) | unsafe PASS: B0 1000, B1 65, B2 141, B3 141, CHRONOGATE 66; CHRONOGATE: 0 false FAIL, 0 FAIL on loss, 30 undecided | synthetic, one corpus, no CI intervals; drift without a mapping is not detected |
| E11 | Opt-in age-consistency check: clock drift in both directions no longer gives unsafe PASS on the benchmark | QEMU + HOST | `bd3e8ba` | `make -C qnx clean all tests`; `scripts/run_unit_qnx.sh`; `bench.py ... --runs-b5` | [`qnx_evidence/2026-12-15_age_check/`](qnx_evidence/2026-12-15_age_check/), [age_check.md](age_check.md) | unsafe PASS 66 → 3 of 1,000, false FAIL 0, coverage loss unchanged (30); off by default and byte-identical; build 0 warnings; unit 22/22 on the second run (first run: `test_async_log` exit 1 with no output, passed alone) | synthetic corpus; band calibrated on one held-out seed; drift during learning not covered |
| E12 | TwinLive research package (experimental, outside CTest): its QNX generator rebuilds bit-identical and writes byte-identical streams, and its six-source monitor run repeats with this repository's monitor | QEMU + HOST | monitor `120a47d`; package as delivered | `native/build.sh`, `native/collect.sh`, `scripts/run_qnx.sh six_repro six.conf`, `research/twinlive/integration_check.py`, `tests/tools/test_six_repro.py` (CI) | [`qnx_evidence/2026-12-15_twinlive/`](qnx_evidence/2026-12-15_twinlive/README.md), [INTEGRATION.md](../research/twinlive/INTEGRATION.md) | binary SHA-256 equal to the delivered one; 12 of 12 streams byte-identical; **396 PASS / 5 INDETERMINATE**, VERIFIED; all 401 verdicts and the twin's input identical to the delivered run (A9) | synthetic values; one emulated target; A9 covers the monitor's verdicts and the twin's input, not the twin's analysis |
| E13 | Age check, member selection: an age below the floor proves a stamp ran ahead, and a member proven outside its tolerance is not selected. The benchmark's last 3 unsafe PASS go, nothing else changes | QEMU + HOST | `6d06385a` | `make -C qnx clean all tests`; `scripts/run_unit_qnx.sh`; `bench.py corpus/v1 --runs ... --runs-b5 runs_b5` | [`qnx_evidence/2026-12-15_age_selection/`](qnx_evidence/2026-12-15_age_selection/README.md) | **unsafe PASS 0** (B5: 672 / 0 / 0 / 30 / 298 / 0); 22 of 22 unit tests on QNX; default config byte-identical (20 of 20 files) | one synthetic corpus; the latency band is a declared contract |
| E7 | The host path of the same demo works from a clean checkout and refuses a QNX run without a target | Linux CI | the branch head | `chronogate.yml` step "Jury demo, host mode" | CI log | see "Linux CI" below | host runs say nothing about QNX timing |

### Linux CI on the release branch

| Workflow | Revision | Run | Result |
|---|---|---|---|
| `chronogate.yml` (ASan+UBSan, Release, Clang, jury demo host mode) | `ed47efb` | [49529146317](https://github.com/olmos2007/CHRONOGATE/actions/runs/49529146317) | success: 70/70 ASan+UBSan, 64/64 Release, 64/64 Clang; jury host mode PASS 80 / FAIL 20 / INDETERMINATE 0, qnx mode refused without a target |
| `dual.yml` (Monitor and Intelligence stress agreement) | `931e79b` | [49527444905](https://github.com/olmos2007/CHRONOGATE/actions/runs/49527444905) | success |
| `chronogate.yml` on `main` before this release | `42b784d` | [49514992993](https://github.com/olmos2007/CHRONOGATE/actions/runs/49514992993) | success |

## Recorded evidence (earlier revisions)

| Claim | Revision | Platform | Artefact | Why it is not "current" |
|---|---|---|---|---|
| Full pass: 6 episodes, gate runs n1/d1/d2 (7/7 faults), T48 repeat, avionics end to end with the QNX monitor and arbiter | `8483fd5` | QEMU | [`qnx_evidence/2026-12-13_full_pass/`](qnx_evidence/2026-12-13_full_pass/), [TEST_REPORT.md](TEST_REPORT.md) | before catch-up batching, hardening, the ring and async logging |
| Catch-up batching: vibration in 1,186 messages instead of 37,810 | `901d1ab` | QEMU | [`qnx_evidence/2026-12-14_catch_up/`](qnx_evidence/2026-12-14_catch_up/) | before async logging |
| BUSY backoff, log row appender, wire fuzz | `93c0ae8` | QEMU | [`qnx_evidence/2026-12-14_hardening/`](qnx_evidence/2026-12-14_hardening/) | before the ring and async logging |
| Shared-memory ring: same verdicts, not faster than `MsgSend` | `e83666e` | QEMU | [`qnx_evidence/2026-12-14_shm_ring/`](qnx_evidence/2026-12-14_shm_ring/), [shm_ring.md](shm_ring.md) | before async logging |
| 5.5-hour endurance of the portable core (synthetic aligned input, three streams) | `f363690` | Linux CI | [run 48587587589](https://github.com/olmos2007/chronogate/actions/runs/48587587589) | core before V3.3; not the full target pipeline |
| Ingest + tick per batch: p50 511–521 ns, p99.9 1.15–2.0 µs, max up to 3.1 ms | `f18df63` | Linux CI | [run 49148289461](https://github.com/olmos2007/chronogate/actions/runs/49148289461) | Linux, not QNX; a shared runner; not WCET and not sensor-to-consumer latency |

## Recorded, not bound (to re-run before relying on them)

| Figure | Where it is written | What is missing |
|---|---|---|
| Vibration on QEMU, sync vs async vs coalesced logging: median drain 130.29 → 31.00 ms, additional late frames 638 → 725 | [engine_logging.md](engine_logging.md) | no evidence directory and no revision; the document itself says no deadline improvement may be inferred |
| Engine twin, current detector: warning 44.65 s, two-channel 44.70 s (onset 40 s) in event time | [engine_logging.md](engine_logging.md) | no evidence directory; [CLAIMS.md](CLAIMS.md) A5 and the walkthrough use 4.55 s from the original detector (see below) |

### Known inconsistency between documents

`CLAIMS.md` A5 and the timeline of `demo.html` / `DEMO_GUIDE.md` say the twin finds the degradation **4.55 s** after onset (window 892). That is the original detector, recorded in the full pass of 2026-12-13 ([TEST_REPORT.md](TEST_REPORT.md), [avionics.md](avionics.md)). The current detector, with its calibration checks, warns at **4.65 s** and confirms on two channels at **4.70 s** ([engine_logging.md](engine_logging.md)). DEMO_GUIDE says the markers illustrate the original detector. Neither figure is end-to-end latency, and both come from a synthetic engine model.

## Not available (BLOCKED)

| Gate | What is needed |
|---|---|
| Any run on QNX hardware | a board with a QNX 8.0 BSP |
| QEMU with hardware acceleration (KVM/WHPX) | a host with acceleration enabled; only TCG is available here |
| ARM64 build and execution | `make -C qnx VARIANT=gcc_ntoaarch64le` with the aarch64 target files, and an aarch64 target |
| Real-time figures (IPC latency, worst-case handler time, priority behaviour) | hardware or an accelerated emulator, and the priority experiments of the roadmap |
| Fault campaign on the target (process kill/stop, timer, disk faults) | the orchestrator of the roadmap (CG-101); not implemented |
| Multi-node (Qnet or another transport) | not implemented |

## How to reproduce the current QNX evidence

```sh
export QNX_SDP=$HOME/qnx800 QNX_KEY=<key given to mkqnximage --ssh-ident>
scripts/jury_demo.sh --doctor --mode qnx
scripts/jury_demo.sh --mode qnx --scenario clock_offset --out runs/release
for s in normal lost_candidate distributed_nodes microgrid vibration; do
  scripts/jury_demo.sh --mode qnx --no-build --scenario $s --out runs/release
done
```

The QNX SDP, the QEMU image (it contains SDP binaries) and the SSH key are licensed to one PC and are not in this repository. Only CHRONOGATE's own binaries' SHA-256, logs and run artefacts are.
