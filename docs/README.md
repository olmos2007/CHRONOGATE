# Documentation index

Start with the [project README](../README.md). The documents below are grouped by purpose. Documents marked
*historical* describe earlier versions and reviews. They are kept for traceability and do not describe the
current state.

## For judges and new readers

| Document | Contents |
|---|---|
| [codelab-temporal-debugging.md](codelab-temporal-debugging.md) | 15-minute codelab: find, prove and reproduce a timing fault with `scripts/jury_demo.sh`, on a host and on QNX |
| [../benchmarks/temporal_baselines/README.md](../benchmarks/temporal_baselines/README.md) | CHRONOGATE against four honest baselines, judged against hidden true times |
| [age_check.md](age_check.md) | opt-in check of each stamp against the monitor's arrival clock: catches clock drift (unsafe PASS 66 → 3 on the benchmark) |
| [fault_campaign.md](fault_campaign.md) | producer and monitor killed or frozen mid-run on QNX, judged by an independent oracle (50 runs) |
| [qnx_evidence/2026-12-15_twinlive/README.md](qnx_evidence/2026-12-15_twinlive/README.md) | six-source engine monitoring on QNX, repeated independently: all 401 verdicts and the twin's input identical (claim A9) |
| [RELEASE_EVIDENCE.md](RELEASE_EVIDENCE.md) | every claim bound to its revision, platform, command and artefact; what is current, recorded or not available |
| [demo.html](demo.html) | Start here. Download and open locally to inspect 1,200 QNX windows (English / Russian). |
| [DEMO_GUIDE.md](DEMO_GUIDE.md) | reproduce the result, verify individual windows and record a walkthrough |
| [ARCHITECTURE.md](ARCHITECTURE.md) | components, QNX process model, window lifecycle, evidence chain, what runs where |
| [RESULTS.md](RESULTS.md) | every test result with its environment and evidence |
| [TEST_REPORT.md](TEST_REPORT.md) | full pass on host and QNX 8.0 in QEMU, every difference explained, risks for reviewers |
| [CLAIMS.md](CLAIMS.md) | every claim, its status (HOST, FORMAL, QEMU, TARGET-PENDING) and the test behind it |
| [qnx_qemu_run.md](qnx_qemu_run.md) | the first QNX 8.0 run in QEMU: setup, results, defects found, how to reproduce |
| [IMPROVEMENTS_SINCE_2026-11-02.md](IMPROVEMENTS_SINCE_2026-11-02.md) | what was built after the hackathon started |
| [DEVPOST.md](DEVPOST.md) | the submission text |

## Using it

| Document | Contents |
|---|---|
| [BUILD_AND_RUN.md](BUILD_AND_RUN.md) | host build and tests, QNX build, QEMU target, supervisor, replay options, receipts |
| [episodes.md](episodes.md) | the three demonstration episodes, one-command reproduction, window cards |
| [usecases.md](usecases.md) | distributed nodes, high-rate vibration, microgrid |
| [avionics.md](avionics.md) | command arbiter, lane reconfiguration, engine twin (synthetic, host and QEMU) |
| [../research/twinlive/INTEGRATION.md](../research/twinlive/INTEGRATION.md) | experimental engine-twin research (TwinLive): live analysis of QNX streams and a six-source monitor run, reproduced on QNX; outside CTest |
| [ros2_mcap.md](ros2_mcap.md) | importing two ROS 2 topics from an MCAP recording |
| [corpus.md](corpus.md) | corpus v1: one synthetic recording, five transforms, expected results |

## Reference

| Document | Contents |
|---|---|
| [protocol.md](protocol.md) | wire protocol 3, message layouts, config digest, request identity, window evidence and verdict |
| [run_artifacts.md](run_artifacts.md) | every file of a run, its schema, counters and COMPLETE rules |
| [validation_contract.md](validation_contract.md) | the one contract both validators implement |
| [contracts.md](contracts.md) | temporal contract language (bounded MTL) |
| [intelligence_tfpg.md](intelligence_tfpg.md) | failure propagation graph, diagnosis, restoration |
| [advanced_f.md](advanced_f.md) | interval clock calibration, UUID generations, signed receipts |
| [early_warning_holdover.md](early_warning_holdover.md) | CUSUM early warning and holdover forecast (experimental) |
| [log_advisor.md](log_advisor.md) | offline log advisor: adaptive state model over seven run-level quantities (experimental) |
| [overhead_host.md](overhead_host.md) | cost of recording in the measured path (Linux) |
| [target_validation.md](target_validation.md) | QNX target checklist T01–T48 and the record of executed steps |
| [research_programs.md](research_programs.md), [../research/RESULTS.md](../research/RESULTS.md) | research scaffolds and stage G experiments with their verdicts |
| [adr/](adr/) | architecture decision records |
| [examples/](examples/) | sample summaries, manifest and windows from a host run |
| `qnx_evidence/` | raw logs, run directories, receipts and reports from the QNX target |
| [evidence/](evidence/) | host test logs of 12–13 December, per stage, and [results/](results/) with the host CI run behind RESULTS.md |

## Historical

| Document | Contents |
|---|---|
| [history/README_previous.md](history/README_previous.md) | the README before the judge-facing rewrite (V3.3 preview, 10 December Linux evidence) |
| [history/AUDIT_RESOLUTION.md](history/AUDIT_RESOLUTION.md) | V2 audit and "Swiss clock" review findings, item by item |
| [CHRONOGATE.html](CHRONOGATE.html) | historical Linux preview, 10 December (Russian) |
| `V3_1_HARDENING_RU.md`, `V3_2_REWORK_RU.md`, `SWISS_CLOCK_R2_REWORK_RU.md`, `DUAL_ENGINE_RU.md`, `CHRONOGATE_PROJECT_STATE_RU.md` | rework notes of earlier versions (Russian) |
| `commit_log_swiss.txt`, `host_test_log.txt`, `baseline/`, `r2_evidence/`, `v31_evidence/`, `v32_evidence/`, `dual_evidence/` | test logs of earlier versions, including logs taken before each fix |
| `history/CODEX_HANDOFF_RU.md`, `history/GIT_LOG.txt`, `history/WIP_b2_lifecycle.patch` | internal handoff notes and a work-in-progress patch from 12 December |
| [history/handoff/](history/handoff/) | review documents and reviewer test benches of 10–12 December (Russian) |
