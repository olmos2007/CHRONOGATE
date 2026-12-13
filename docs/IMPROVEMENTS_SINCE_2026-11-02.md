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

State after F: 51 of 51 CTest tests pass with gcc ASan/UBSan and in Release; 46 of 46 non-slow tests pass with clang. Logs are in `handoff/evidence_2026-12-13/`.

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

## Still open

- QNX SDP 8.0 build, target unit tests and the day-1 probe (`docs/target_validation.md`); the episodes and use cases on the target (`scripts/run_episodes_qnx.sh`).
- Qnet: the monitor attaches a local name; cross-node producers are not implemented.
- Demo video.
