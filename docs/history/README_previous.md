> **Historical.** This was the repository README until 13 December 2026, when it was replaced by the
> judge-facing [README](../../README.md). Paths in it are relative to the repository root. The operator
> sections now live, updated, in [docs/BUILD_AND_RUN.md](../BUILD_AND_RUN.md).

# CHRONOGATE V3.3 preview

Monitor records temporal evidence in C. Intelligence reads verified run artifacts offline.
The Linux results below do not qualify QNX timing, scheduling, IPC or deployment.

**[Демонстрация для жюри](../CHRONOGATE.html)**. Скачайте HTML и откройте его локально.
Сначала покажите норму, затем сбой датчика и переполнение. При сбое одно доказанное
нарушение меняет вывод. При потере кандидатов система оставляет вывод неопределённым.
В четвёртом сценарии сравните 2 399 превышений и три неполных окна из 8 000.
Это воспроизведение сохранённых результатов. Для свежих данных откройте сводку Actions.

## Evidence and scope · 10 December 2026

| Evidence | How to interpret it |
|---|---|
| [Original endurance log](https://github.com/olmos2007/CHRONOGATE/actions/runs/48522042283) | 19,800.001 s, 187,955,699,712 frames, 62,651,899,904 windows after flush. The largest gap between checkpoints of 4,096 batches was 6.6 ms. Synthetic aligned inputs, one process. |
| [Post-change endurance run](https://github.com/olmos2007/CHRONOGATE/actions/runs/48587587589) | Check the final PASS line and process exit before citing the revised core. The long stream exercises ordinary alignment. The short preflight separately tests the drop-oldest regression. |
| [Cross-engine matrix and Linux profile](https://github.com/olmos2007/CHRONOGATE/actions/runs/48588063168) | Four scenarios times four batch caps. Counts include repeated inputs. FAIL is expected for proven skew. UNKNOWN is expected when loss compromises selection. The comparison independently checks status from exported bounds, not raw sensor physics. |
| [Regression matrix](https://github.com/olmos2007/CHRONOGATE/actions/runs/48588063312) | Debug sanitizers, Release and Clang. Repeated configurations share tests. |

The profile times ingest plus tick for three synthetic frames per batch, including the
window callback when triggered. It excludes transport, acquisition and persistent logging.
Each trial warms up for 20,000 batches and records 1,000,000 samples. Percentiles use
nearest ranks. The separate five-second soak measures whole-process peak RSS without
the latency sample array. Compare machines cautiously. An earlier runner recorded a
[5.66 ms outlier](https://github.com/olmos2007/CHRONOGATE/actions/runs/48587411816).

### Changes and compatibility

* Admission collects same-batch reference reservations even under drop_oldest.
  Actual capacity overflow still follows the documented eviction policy. The regression
  reverses the order of an old member and its reference across the retention boundary.
* The portable client transition permits retry only for a validated BUSY within budget.
  Ambiguous transport outcomes terminate the request. Platform clocks, waits and transport
  stay separate. The host automaton (core/cg_client_fsm.c) and cg_replay share this transition.
  Schema /3 counts busy_replies and retry_attempts separately (legacy /2 busy_retries counted
  BUSY replies). Analytics also reports retry attempts actually observed by Monitor.
* A pressure-flagged apparent violation alone cannot prove the skew contract failed.
  A separate clean violation still proves FAIL even if other windows are incomplete.
  Evidence coverage, raw status counts and contract verdict are separate fields.
  Consumer support uses the declared k-of-n threshold. Reduced support never proves
  actual consumer downtime. Incident links describe possible dependencies.
* The strict Python reader hashes chunks, spools large CSV snapshots to temporary disk,
  checks reply correlation and validates complete retry histories. Diagnostic reads
  remain unverified. Existing byte and row budgets still apply. Parsed records, joins
  and exact percentile sorting still consume memory proportional to the bounded input.
* Reports include a consistency receipt binding the exact manifest, run ID and observed
  supervisor evidence. Keep a separate copy outside the run. The CLI uses an atomic
  no-overwrite hard link and needs a filesystem supporting links. A host run may have
  no supervisor record. Final QNX receipts require a COMPLETE supervisor record.
  Receipts are unsigned. An independently trusted copy is necessary to detect replacement.

```sh
python3 tools/run_receipt.py RUN --mode host --write receipt.json
python3 tools/run_receipt.py RUN --mode host --verify receipt.json
sh ci/host_ci.sh
```

Remaining gates include native QNX compilation and target tests, full C/Python validator
parity, bounded external joins for very large runs, signed evidence and a complete
shared client lifecycle beyond reply decisions. Preserve the original logs when comparing
versions. Do not infer a worst-case deadline from hosted Linux percentiles.

---

# V3.2 — Dual Engine Verified Core (host-tested)

See `docs/V3_2_REWORK_RU.md` for the new regression evidence, independent small-case oracle,
strict overflow policy, stronger window validation and redundancy simulation. QNX target gates remain BLOCKED.

# CHRONOGATE V3.1 — Dual Engine hardening

See `docs/V3_1_HARDENING_RU.md` for the new audit disposition and actual host test logs. The original audit resolution and V3 evidence are historical, not a new target validation.

Temporal-integrity monitor for multi-sensor streams on **QNX SDP 8.0**.
Two QNX processes talk over native message passing: `cg_replay` plays sensor streams,
`cg_monitor` checks *when* each message was made and whether messages from different sensors may be
compared: sequence integrity (8/16/32/64-bit wrap-around, reorder window, sensor restarts),
clock domains with mapping uncertainty, age, and multi-rate alignment windows by **event time**.

> **Status: host-tested prototype, observe-only.**
> - **Tested on a Linux host:** the portable core, the protocol checks and the run tooling (unit, end-to-end and fault-injection tests).
> - **Not yet on QNX:** the QNX build has not been compiled or run on a target, so there are no QNX performance figures. Every target gate is BLOCKED; see `docs/target_validation.md`.
> - **Limits:** not a safety-certified component and no hard real-time claim. It never blocks or alters control signals.
> - **Reviews:** both independent reviews (the V2 audit and the "Swiss clock" review), and how each finding was handled, are in `AUDIT_RESOLUTION.md`.

## Layout

```
include/       public headers; cg_protocol.h pins the wire ABI with _Static_assert
core/          portable C11 core (no QNX API): sequence, clock, alignment, core, dispatch, log, config,
               checked time arithmetic, reply checks, summaries, SHA-256
simulator/     deterministic scenario generator with fault injection
replay/        scenario CSV reader/writer, batching shared by cg_replay and the host tool
qnx/           cg_monitor, cg_replay and the qcc Makefile (not yet built with a real SDP)
arbiter/       command arbiter for an untrusted controller (library + cg_arbiter_host); QNX resource
               manager in qnx/cg_arbiter/ (docs/avionics.md)
host/          cg_host_sim: the same dispatch + core in virtual time (host development only)
tools/         cg_runcheck (C: seal / --verify a run), analyze_run.py (strict analysis),
               plot_metrics.py (SVG charts of a verified run), bench_summary.py
scripts/       run_qnx.sh: one supervised run on the target; run_qnx_bench.sh: benchmark matrix
ci/            host_ci.sh: the whole host suite (ASan/UBSan, Release, clang)
config/        demo.conf (with faults), normal.conf (baseline)
tests/         unit/ (host and target), e2e/ (CTest scripts), fixtures/, script/, tools/
docs/          protocol.md, run_artifacts.md, target_validation.md, adr/, examples/, baseline/ (pre-fix logs)
AUDIT_RESOLUTION.md, CHANGELOG.md
```

## Build and test on a host (Linux/macOS)

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Tests build with AddressSanitizer and UBSan (`-DCG_SANITIZE=OFF` to disable).
End-to-end tests run whole scenarios through `cg_host_sim` and judge them by exit code, sanitizer
output and `cg_runcheck` (never by matching stdout): the baseline must produce exactly one anomaly (the
camera on an unknown clock), the fault scenario a fixed set; malformed scenarios, a disk-full log and
damaged run directories must fail. `ci/host_ci.sh` runs the whole host suite.

```sh
./build/cg_host_sim -c config/demo.conf -o logs/host_demo -r host_demo
./build/cg_runcheck logs/host_demo --host           # seals: manifest.json, exit 0 only if COMPLETE
./build/cg_runcheck --verify logs/host_demo --host  # later: nothing changed since sealing?
python3 tools/analyze_run.py logs/host_demo --mode host
python3 tools/plot_metrics.py logs/host_demo --mode host --out logs/host_demo_plots
```

`cg_host_sim` uses virtual time. It validates the logic and the log format; it says nothing about QNX IPC
cost or real-time behaviour.

## Build for QNX SDP 8.0

```sh
source ~/qnx800/qnxsdp-env.sh
make -C qnx                              # x86_64 (QEMU); VARIANT=gcc_ntoaarch64le for aarch64 boards
make -C qnx tests                        # unit tests for the target (run them from the repo root: they read config/)
```

Optional flags: `DEMO_SHUTDOWN=1` (accept the SHUTDOWN command; isolated tests only),
`ACCEPT_IO_CONNECT=1` (see the day-1 probe below).

On a Windows host, open a command prompt, run `qnxsdp-env.bat` from your SDP 8.0 installation, then
`make -C qnx`. For the host tests on Windows use WSL or MSYS2 (gcc/clang); MSVC is not supported.

Copy `qnx/build/<variant>/` (cg_monitor, cg_replay, cg_runcheck, cg_monotime), `config/` and `scripts/` to the target,
then run as root (or grant `PROCMGR_AID_PUBLIC_CHANNEL`: `name_attach()` creates a public channel):

```sh
BIN=./qnx/build/gcc_ntox86_64 sh scripts/run_qnx.sh run_001 config/demo.conf
# -> /tmp/chronogate_runs/run_001/{events,windows,batches,ipc,scenario}.csv, *_summary.json,
#    manifest.json, run_status.txt; exit 0 only if COMPLETE
PLATFORM=qemu-x86_64 sh scripts/run_qnx_bench.sh bench_001   # matrix: normal/demo/flood x batch 1/8/16/32
```

The supervisor, `run_qnx.sh`, works as follows:

* **Phases.** It runs the phases STARTUP, RUN, STOP, VALIDATE and FINALIZE, each with its own limit and all inside a total budget.
* **Clock.** The shell supervisor obtains monotonic seconds from `cg_monotime`; phase waits are coarse (one-second polling). Cleanup grace and OS stalls are not hard real-time bounded.
* **One snapshot.** It gives both processes the same config snapshot.
* **Stopping.** It stops only its own processes, by PID: TERM, then KILL, then it reports the process without waiting for ever.
* **Validation.** It runs `cg_runcheck` under a watchdog as well.
* **Signals.** A second signal during cleanup does not abort the cleanup.
* **Result.** It marks the run TIMEOUT, INTERRUPTED, INCOMPLETE or ERROR. COMPLETE needs cg_replay, cg_monitor and cg_runcheck all to succeed.

Manual use:

1. `cg_monitor -c CFG -o RUN_DIR -r RUN_ID &`
2. `cg_replay -c CFG -o RUN_DIR -r RUN_ID`
3. `kill -TERM` the monitor.
4. `cg_runcheck RUN_DIR`

`cg_replay` options: `-s FILE` replay a scenario CSV instead of simulating, `-p MS` batch period,
`-b N` max frames per batch, `-x SPEED` time scale (0.01..100; 0 = flood, IPC benchmark only),
`--ipc-timeout-ms`, `--run-deadline-s`, `--retries`, `--retry-sleep-us`, `--busy-deadline-ms`,
`--on-busy drop|abort`, `--shutdown`, `--overwrite`, `--fsync`. How it behaves:

* **Deadlines.** Every sleep, send, retry and control request is clipped to one run deadline plus a per-phase deadline (`core/cg_budget.c`). It never sleeps towards a send time that lies beyond the deadline.
* **Retry policy (V3.1).** The first request uses the IPC/run budget, the BUSY phase begins only on the first explicit BUSY reply. Zero retry pause means immediate retry. Since V3.3 a phase limit is explicit (`cg_limit_t`: UNLIMITED, or LIMITED to N ns where LIMITED 0 has already expired); `--busy-deadline-ms` takes N > 0 or `none` (no BUSY time limit) and refuses `0` - use `--retries 0` for no retries (R32-01). An IPC is not started with less than min(1 ms, configured timeout) left. Host and QNX share these portable decisions, but still have separate orchestration and transport.
* **Unknown outcomes.** A timeout or transport error ends the run as INCOMPLETE without resending, because the outcome is unknown. Only an explicit BUSY is retried, with the same `request_id`.
* **Clock failures.** A failed clock read or sleep makes the run ERROR. It is never logged as a zero measurement.

### Day-1 probe (`_IO_CONNECT`)

The server follows the SDP 8.0 `name_attach()` example: every message with `type <= _IO_MAX` gets
`MsgError(ENOSYS)`. `cg_monitor` prints the first 16 such messages:

```
cg_monitor: probe: system message type=0x0100 msglen=... -> ENOSYS
```

If `cg_replay` then fails in `name_open()` (rather than connecting and printing `connected`), your target
expects an `EOK` reply to `_IO_CONNECT`: rebuild with `make -C qnx ACCEPT_IO_CONNECT=1`.
Record what you observed in the README of the submission.

## Logs and run artefacts

Every file of a run, its schema, the counter dictionary and the COMPLETE rules are in `docs/run_artifacts.md`.

* **Three distributions, kept separate.** IPC round trip (`ipc.csv`), server handler and core processing (`batches.csv`). Rows are joined by `(request_id, attempt)`.
* **One row per window.** `windows.csv` has one row per window, with its status and close reason.
* **Logging.** Events are copied into a RAM ring in the hot path. They are written **after** `MsgReply()` and on timer pulses.
* **Drain cost.** Each drain is measured against `[monitor] drain_budget`, with a histogram in `server_summary.json`, because it delays the next `MsgReceive`. Why there is no writer thread yet: `docs/adr/0001-log-writer.md`.
* **Failures.** A full ring or any log I/O error makes the run INCOMPLETE.

## Events

| Event | Meaning |
|---|---|
| `ACCEPT` | frame processed (carries `age_ns`, `map_valid`) |
| `DUPLICATE`, `GAP_PENDING`, `GAP_CONFIRMED`, `REORDERED`, `STALE_SEQUENCE`, `SEQ_AMBIGUOUS` | sequence integrity; a gap is provisional until it leaves the per-source reorder window |
| `SOURCE_RESTART` | a **greater** generation (`boot_id` is a monotonic generation number): new epoch, not a gap; open windows of its group end ABORTED/RESTART and the restarted member's samples are purged |
| `STALE_EPOCH` | a packet of **any older** generation: rejected, no state changes (the generation never rolls back or wraps) |
| `CLOCK_DOMAIN_UNKNOWN`, `CLOCK_MAPPING_UNCERTAIN` | no comparable time: age and skew are not computed (logged on transition) |
| `CLOCK_DOMAIN_MISMATCH` | the frame names another clock domain than its source's: rejected before any state changes |
| `FUTURE_TIMESTAMP` | capture after arrival beyond the uncertainty |
| `AGE_EXCEEDED` / `AGE_UNCERTAIN` | age − uncertainty above `max_age` (proven) / the interval straddles `max_age` |
| `ALIGN_OK`, `SKEW_EXCEEDED`, `SKEW_UNCERTAIN`, `ALIGN_INCOMPLETE`, `WINDOW_ABORTED` | the single outcome event of a window (status), with `window_id` and `close_reason` (READY, TIMEOUT, FLUSH, OVERFLOW, RESTART, DISCONNECT); skew bounds below |
| `MISSING_SAMPLE`, `NO_MATCH_IN_WINDOW` | member had no sample / none within tolerance |
| `WINDOW_TIMEOUT` / `MEMBER_NOT_READY` | member not ready when the window's full receive-time timeout ran out / when it was closed early (FLUSH, OVERFLOW, DISCONNECT) |
| `SAMPLE_EVICTED` | under backpressure, a member sample no open window needed, after waiting the group timeout, was given up so the stream keeps moving (P0-03) |
| `LATE_SAMPLE` | arrived after a window that needed it closed; the closed window is not rewritten |
| `SOURCE_NEVER_SEEN` | no first frame within `first_arrival_timeout` of the session start |
| `SOURCE_SILENT` / `SOURCE_RECOVERED` | no arrival for `silence_timeout` (timer pulse) / first frame afterwards (not an anomaly) |
| `QUEUE_OVERFLOW`, `BACKPRESSURE` | `drop_oldest` eviction (sample or window) / batch refused with `BUSY` |
| `UNKNOWN_SOURCE`, `INVALID_FRAME` | frame rejected |
| `CLIENT_DISCONNECTED` | client vanished without FLUSH; windows force-closed |

After FLUSH every source is DRAINED: the end of the data produces no silence or never-seen reports.

The window rules:

* **One outcome.** Every window ends once. Counters by status and by close reason each add up to `windows_closed`, and `cg_runcheck` checks that ledger.
* **Backpressure policies.** `backpressure` (existing adaptive default) permits logged eviction of expired unneeded samples. `strict_backpressure` refuses the whole batch rather than evicting under pressure and stops replay when the BUSY retry budget expires (QNX client source only, target pending). Since V3.3 it refuses to start unless every group member declares `rate_hz` and `ceil(rate_hz × (retention + tolerance)) + 2 ≤ 256` (`RETENTION_ENVELOPE`): otherwise a reference blackout longer than about 256 / rate seconds would fill the buffer and stop the run (S32-01). Traffic above the declared rate still ends in the controlled strict stop. `drop_oldest` explicitly evicts the oldest buffered entry. Normal event-time retention is still active in every mode; strict mode is not a lossless archival store. Time can advance independently on BUSY. The adaptive timeout + tick recovery bound applies only when enough unprotected samples become reclaimable. A batch whose references protect too many samples may remain BUSY until the client budget ends.
* **Pressure flag.** A window whose span may have lost samples through capacity eviction or ordinary retention before its reference arrived is flagged `pressure`. Retention never removes a sample needed by an open window; admission and commit share reservations for references in the same batch. An arrival at or after the receive-time deadline cannot affect that window.

## Time model

* Matching uses normalised **capture** time only; arrival time drives age, timeouts and silence. Equal distances select the earlier nominal time; among equal timestamps choose the lowest declared uncertainty.
* `monotonic` domain: the source stamps with the target's `CLOCK_MONOTONIC` (simulated sensors).
* `linear` domain: `t = raw · scale_num / scale_den + offset`, plus `uncertainty`.
  Above `max_mapping_uncertainty` the source is not compared. `unknown` domain: never compared.
* A source has exactly one domain; a frame naming another one is rejected (no silent remapping).
* The offset is never estimated from the first packet: that would fold the first packet's latency into
  every later age and turn latency differences between sensors into false skew.
* Uncertainty is carried, not hidden: age is `[age − u, age + u]`; a window's skew has bounds
  `upper = max(t+u) − min(t−u)`, `lower = max(0, max(t−u) − min(t+u))`. Only a lower bound above the
  limit is reported as a proven violation; a straddling interval is reported as `*_UNCERTAIN`.
  Matching to a window uses nominal times. Metadata uncertainty is not a physical accuracy claim.
* `cg_replay` rebases scenario times on its own `CLOCK_MONOTONIC` with checked arithmetic and rejects a
  scenario whose times are not representable before sending anything. In REPLAY of recorded data, age
  measures this delivery path, not the original sensor latency.

## Configuration

INI-style, read by both processes at start-up (never in the hot path), `config_schema = 1` required.
Durations take `ns/us/ms/s` suffixes; numbers are plain decimal (no sign, hex or octal). Sections:
`[monitor]`, `[scenario]`, `[domain N]`, `[source N]`, `[group N]`, `[fault N]`. Unknown keys and
duplicate ids are errors with a line number. Cross-checks:

* `retention >= tolerance + max_lateness` for every group member;
* the estimated buffer envelope (not a measured rate guarantee; missing `rate_hz` emits a warning): `(floor(2·tolerance·rate_hz) + 2) × 32` open windows must fit the 256-sample buffer;
* group `timeout >= tick`;
* `1ms <= tick <= 10s`;
* `duration <= max_horizon <= 30 days`;
* restart faults must raise `new_boot_id`.

Both processes must run the same **effective** configuration. HELLO carries its canonical digest, and a mismatch is refused before any data is sent.
Per source: `silence_timeout`, `first_arrival_timeout` (default = `silence_timeout`, 0 disables).
See `config/demo.conf`. Static memory on x86_64 (printed at start, in the summary): core ≈ 150 KB, log rings ≈ 2 MB.

Fault types: `drop`, `duplicate`, `delay`, `reorder`, `restart`, `skew`. The scenario CSV records the
fault that shaped each frame; labels must match a `[fault]` of the config. The labels are used only by
the analyser, never by the monitor.

## Analysis

```sh
python3 tools/analyze_run.py RUN_DIR --mode qnx    # or --mode host; --json report.json
```

Strict, exit 2 on any violation. It refuses:

* runs without a COMPLETE manifest;
* files whose size or SHA-256 differs from the manifest;
* mixed run ids;
* wrong headers or non-numeric fields;
* a window ledger that does not add up.

The exact in-memory Python reader rejects input above 128 MiB aggregate, 250,000 CSV rows aggregate or a 1 MiB manifest. This is an input budget, not a measured RSS bound; larger runs need a streaming analyzer or smaller independent runs. `ANALYSIS_TIMEOUT_S` (default 120 s) bounds each Python analysis and the benchmark summary when `ANALYZE=1`. An existing `run_status.txt` is checked separately from the sealed manifest (it is NOT hash-bound to the manifest); manual runs without it are labelled NOT_RECORDED. The report separates execution status, evidence integrity and reported temporal anomalies. The final receipt binds them: `python3 tools/run_receipt.py RUN --mode qnx --write ../RUN.receipt.json` after the supervisor finishes, `--verify` later (see `docs/run_artifacts.md`, "Final receipt"). It is kept outside the run directory and is unsigned.

It reads every expected sealed file once and hashes those very bytes. Reports core, handler (QNX only) and IPC round-trip percentiles separately (successful and
BUSY attempts apart), frames per batch, age per source, tick lag and drain cost, then a provisional
fault attribution: each injected fault is matched against the events of its labelled frames, and every
other anomaly is attributed to at most one fault or listed as an unattributed candidate (not a
confirmed false positive). Percentiles are samples, not worst-case bounds.

`tools/plot_metrics.py` draws five SVG charts and an `index.html`, only from a verified run:

* anomalies over time;
* window close latency by status and reason;
* latency percentiles;
* queue depth;
* log drain.

## Avionics demonstrations

`BUILD=build/dev sh scripts/avionics.sh runs/avionics` flies a synthetic aircraft whose scripted "AI"
autopilot is supervised by a formally checked command arbiter that trusts only CHRONOGATE PASS verdicts,
reconfigures from lane A to lane B on sensor loss, and runs an engine twin that detects degradation only on
proven windows. Synthetic models, no certification or flight-safety claim; the QNX resource manager is
TARGET-PENDING. See `docs/avionics.md` and `docs/CLAIMS.md` (A1–A6).

## Not done yet

* **QNX.** Building and running on QNX SDP 8.0 (see `docs/target_validation.md`, which lists every BLOCKED gate).
* **Measurements.** No measured numbers yet. QEMU and hardware are to be reported separately.
* **Log writer.** A writer thread for the log, only if the measured drain cost requires it (ADR 0001).
* **Later features, not started:** a streaming analyzer for multi-hour logs, runtime rate-envelope enforcement, an explicit policy for different reference sequences with identical timestamps, a reply cache for idempotent retries (P1-05), mapping versions and calibration (P1-02), independent labelled scenarios (P1-11), and advanced stream health, fully general Temporal Integrity Contracts, a real-source adapter. V3 provides basic offline contracts only.

## License

MIT, see `LICENSE`.

## Dual Engine (V3 initial integration)

The existing R2 Monitor remains independent. The optional **Temporal Intelligence & Resilience Engine** consumes strictly verified completed run artifacts, with a declared dependency graph, observed age/skew contracts, historical status, incident clusters and investigation candidates, observed age trends, structural source-unavailable what-if, and offline HTML/JSON reporting. It does not control equipment or infer proven root causes. See [dual engine guide (RU)](../DUAL_ENGINE_RU.md).

```sh
python3 tools/intelligence_run.py logs/host_demo --mode host --policy config/intelligence_demo.json --out logs/host_demo_intelligence
```

Output must be a new directory outside the sealed input run. The same offline tool accepts verified QNX-mode logs, but no real QNX run has been performed for this version.
