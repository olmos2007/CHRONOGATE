# Improvements made after 2 November 2026

The QNX Global Hackathon asks for a description of what changed after 02.11.2026. This list follows the dated records in the repository: git history, `docs/commit_log_swiss.txt` and `GIT_LOG.txt`, all between 9 and 13 December 2026. Test names refer to `docs/CLAIMS.md`.

## 9 December: Swiss-clock rework (protocol 3)

Recorded in `docs/commit_log_swiss.txt` (base `8752375`):
- Config digest in HELLO, `request_id` and `attempt` in every batch, DUPLICATE status.
- Monotonic generations, `STALE_EPOCH`.
- One outcome per window with a close reason; sealed manifests verified before parsing.

## 10 December: V3.3 preview (34 commits on `main`)

- Exact nearest-rank P99.9; 1,000,000-batch ingest measurement; 5 h 30 Linux endurance run.
- Retry histories and IPC pairs checked end to end; ambiguous replies never retried.
- Shared post-attempt decision `cg_after_attempt` for host and QNX replay.
- External consistency receipts, streamed CSV snapshots, GitHub Actions for both engines.
- Offline jury walkthrough (`docs/CHRONOGATE.html`).

## 12–13 December: V3.3 Verified Core (stages B–G)

| Stage | What changed | Proof |
|---|---|---|
| B1 | Exact upper skew bound | enumeration + Z3 oracles |
| B2 | One sample lifecycle rule, loss ledger, window evidence and verdict | `lifecycle`, `split_fuzz` |
| B3 | Schema /3 artefacts; legacy /2 read only | `legacy_schema` |
| B4 | One validation contract for C and Python | `validator_parity` (47 mutations) |
| B5 | Ideal reference model and SMT model of the drop rule | `lifecycle_reference`, `lifecycle_smt` |
| C1 | Retention envelope checked before the start | `resource_envelope` |
| C2 | Explicit phase limits; BUSY replies and retries counted apart | `budget`, `strict_pressure` |
| C3 | One portable client automaton | `client_fsm` |
| D1 | Final run receipt, published once outside the run directory | `run_receipt` |
| — | `main` and the V3.3 line unified into one line | full CTest, CI |
| D2 | Temporal contracts (bounded MTL, PASS / FAIL / UNKNOWN) | `contracts` |
| D3 | Streaming verifier for long runs | `stream_verify` |
| E | Timed failure propagation graph, SMT hypotheses, MILP restoration | `tfpg` |
| F | Interval clock calibration, UUID generations, signed receipts; QNX Makefile builds every core source | `calib`, `generation`, `receipt_sign` |
| G | Research experiments against baselines: CUSUM early warning and RC holdover estimator kept; TDA, expert router, MoE, diffusion not kept | `research/RESULTS.md`, `research_g` |

State after F: 51 of 51 CTest tests pass with gcc ASan/UBSan and in Release; 46 of 46 non-slow tests pass with clang. Logs are in `docs/evidence/host_2026-12-13/`.

## 13 December: review integration and use cases

| Item | What | Evidence |
|---|---|---|
| — | Window cards from the monitor's own selection (`WINDOW_MEMBER`); both validators re-measure skew, L and U | `validator_parity`, `episodes` |
| — | One-command reproduction, self-contained HTML report, JUnit XML; three QEMU episodes prepared | `episodes` |
| — | G1 early warning in the Intelligence report; G3 holdover forecast beside the F1 interval (F1 window 30 s) | `early_warning`, `holdover` |
| — | Run comparison by reference event; observation overhead on the host; ROS 2 / MCAP import of two topics | `run_diff`, `overhead`, `mcap_import` |
| — | Corpus v1 (synthetic): five transforms, hidden injection log, expected results | `corpus` |
| — | Research programs 1–3: host scaffolds on synthetic data, hardware parts PROPOSED | `research_programs` |
| U1 | Use case: distributed nodes leaving and rejoining with a new generation | `usecases` |
| U2 | Use case: 25.6 kHz vibration stream, burst loss and late samples located exactly | `usecases` |
| U3 | Use case: microgrid on grid loss, PV inverter loses time sync | `usecases` |

## 13 December: avionics demonstrations (#3)

| Item | What | Evidence |
|---|---|---|
| A1, A2 | Command arbiter for an untrusted controller: integer decision path, 92 of 92 SMT properties on its reference model, C equal to the model on 90,001 frames | `arbiter`, `arbiter_smt`, `arbiter_diff`, `arbiter_stream` |
| A3, A4 | Synthetic autopilot scenario: AoA at most 11.14° with CHRONOGATE verdicts (17.8° with latest values called PASS, 25° without the arbiter); lane reconfiguration A → B → FALLBACK → A | `avionics` |
| A5 | Engine digital twin: degradation found 4.55 s after onset with no false alarm on PASS windows only | `avionics` |
| A6 | The arbiter as a QNX resource manager (`/dev/cg_arbiter`, devctl) | `qnx/cg_arbiter/` |

## 13 December: first QNX 8.0 target run in QEMU (#4)

Built with QNX SDP 8.0.6 (`qcc` 12.2.0, no warnings) and run on QNX 8.0 x86_64 in QEMU with software emulation (`docs/qnx_qemu_run.md`, evidence in `docs/qnx_evidence/2026-12-13_qemu_x86_64/`):

- 19 of 19 unit tests on the target; day-1 probe: `name_attach` and `name_open` work, `ACCEPT_IO_CONNECT` stays 0.
- `normal.conf` with exactly the 1 expected anomaly, `demo.conf` with 7 of 7 faults, a repeat run with 100 of 100 identical windows.
- All six episodes and use cases sealed with the host's window counts; five AS EXPECTED, `vibration` with the expected verdicts but more `AGE_EXCEEDED` events, because the emulator cannot deliver 37,810 frames/s in time.
- The arbiter resource manager: 317 of 317 checks on the target, 30,001 frames byte-identical to the host process.
- Two defects found and fixed: `run_qnx.sh` under QNX `ksh` with `set -u`, and `cg_replay` not yet using the shared client automaton.

## 13 December: judge-facing documentation (#5)

English README, `docs/ARCHITECTURE.md`, `docs/RESULTS.md` (host CI: gcc ASan+UBSan 66/66, Release 60/60, clang 60/60), `docs/BUILD_AND_RUN.md`; internal files moved from the repository root to `docs/history/` and `docs/evidence/`.

## 13 December: full test pass (#6)

A second, complete pass on the host matrix and on QNX 8.0 in QEMU after a clean rebuild, now including the avionics scenarios with the QNX monitor and the QNX arbiter process: every figure equal to the host's. `tools/avionics_sim.py --mode qnx` and `tools/arbiter_over_ssh.py` were added for it. Analysis and risks: `docs/TEST_REPORT.md`.

## Still open

- QNX hardware, or QEMU with hardware acceleration, and real-time figures (`docs/target_validation.md`).
- Config-digest refusal on the target (step 3.4) and the fault-injection target gates.
- Qnet: the monitor attaches a local name; cross-node producers are not implemented.
- Demo video.
