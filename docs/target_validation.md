# QNX SDP 8.0 target validation checklist

**Status (2026-12-13): sections 1-3, the episodes and T45a, T45b and T48 have been executed on QNX 8.0 x86_64 in QEMU with software emulation (TCG); see the record in section 7 and `docs/qnx_qemu_run.md`. Everything else is still BLOCKED, and nothing has run on hardware or with hardware acceleration.** While the code was written there was no `qcc` and no QNX target. Host tests do not replace these steps, and a Linux stand-in is never a substitute for a QNX result.

* **Recording.** Record every run in a copy of the table at the end.
* **Numbering.** The IDs T01–T48 are those of the Swiss-clock review (section 6 of `CHRONOGATE_MASTER_REWORK_SWISS_CLOCK_RU.md`). The older T-numbers of the first audit are kept in brackets where they differ.
* **Isolation.** Run everything on an isolated test target, never on a system that controls equipment.

## 0. Record the setup

* **Toolchain.** The SDP version and patch level, the `qcc -V` variant and the host OS.
* **Target.** Either QEMU (which image, how many CPUs) or a board (model, BSP). Also record `uname -a` on the target.
* **Sources.** The source revision (`git rev-parse HEAD`, or the bundle's SHA-256) and the `sha256sum` of the binaries.
* **Separation.** Keep QEMU and hardware results apart, and never mix their numbers. `run_qnx_bench.sh` has a `PLATFORM` label for this.

## 1. Build (T41; T47 for aarch64)

```sh
source ~/qnx800/qnxsdp-env.sh          # Windows: qnxsdp-env.bat
make -C qnx clean all tests             # VARIANT=gcc_ntoaarch64le for aarch64 (T47, only if an SDK/target exists)
```

* **Expected.** No errors. Warnings are recorded, not ignored.
* **Flags.** Changing a flag (for example `DEMO_SHUTDOWN=1`) must rebuild everything; the flags are stamped in `qnx/build/<variant>/build.flags`.
* **ABI.** The `_Static_assert`s in `include/cg_protocol.h` check the target ABI at compile time.

## 2. Unit tests on the target (T41)

Copy `qnx/build/<variant>/test_*` and `config/` to the target. From the directory that holds `config/`, run each `test_*` and keep its stdout, stderr and exit code.

There are 15 tests: protocol, sequence, clock, alignment, core, dispatch, config, scenario, time, client, summary, p1, swiss, budget and log. All of them must exit 0.

## 3. Day-1 probe (T27)

1. Start the monitor: `./cg_monitor -c config/normal.conf -o /tmp/r1 -r r1 &`. It prints `serving ...`. If `name_attach` fails with `EPERM`, run as root or grant `PROCMGR_AID_PUBLIC_CHANNEL`.
2. Start the client: `./cg_replay -c config/normal.conf -o /tmp/r1 -r r1`.
3. Look for `cg_monitor: probe: system message type=...` lines. If `name_open()` fails and the probe shows `type=0x0100` (`_IO_CONNECT`) answered with `ENOSYS`:
   * rebuild with `ACCEPT_IO_CONNECT=1` and repeat;
   * decide this flag only from what you observed, and write the observation down.
4. A different config file on the client side (change one threshold) must give `HELLO refused: ... config digest`, and the monitor must log no data (T09, T10, T34).

## 4. Functional runs

| ID | Command / action | Expected |
|---|---|---|
| T45a [T17a] | `sh scripts/run_qnx.sh n1 config/normal.conf` | `run_status.txt` COMPLETE with `end_phase=FINALIZE`; `cg_runcheck --verify` VERIFIED; exactly 1 anomaly (the camera clock); the window ledger adds up |
| T45b [T17b] | `sh scripts/run_qnx.sh d1 config/demo.conf` | COMPLETE. On the host, after copying the run back, `python3 tools/analyze_run.py RUN --mode qnx` reports 7/7 faults and the integrity VERIFIED |
| T48 [T16] | run `d2` with the same config | same event types and counts, same `windows.csv` statuses and reasons as `d1` (the timing columns differ) |
| T13 [T05] | one GPS frame (a one-row scenario CSV), then no traffic | `windows.csv`: one window with reason TIMEOUT, closed within `timeout + tick + measured tick lag` |
| T44 [T04] | `make -C qnx clean all TEST_FAIL_TIMER=1`, start cg_monitor | exits non-zero at start-up; `server_summary.json` INCOMPLETE (`abnormal_stop`, `timer_unavailable`). Rebuild without the flag afterwards |
| T28 [T07] | `kill -KILL` cg_replay in the middle of a run | the monitor logs `CLIENT_DISCONNECTED`, closes windows with reason DISCONNECT and keeps serving; that run is INCOMPLETE; a new run (new directory) can start |
| T25 [T08] | `kill -STOP` cg_monitor, then start cg_replay | the client's HELLO or batch ends with `ipc_timeout` (a SEND-blocked timeout) → INCOMPLETE; `run_qnx.sh` ends the run |
| T26 [T08b] | `kill -STOP` cg_monitor while cg_replay is REPLY-blocked | the client stays blocked (`_NTO_CHF_UNBLOCK`); `run_qnx.sh` stops it → TIMEOUT. **Record what really happens**: this confirms or refutes the documented semantics |
| T19/T23 [T09] | `-b 32 -x 0` against a config with small buffers | BUSY retries bounded by `--busy-deadline-ms`; no partial commit (`accepted == rejected == 0` on BUSY rows of `ipc.csv`); `SAMPLE_EVICTED` only for samples no window needed |
| T18 | a member stream with no reference (scenario without GPS rows), retention 5 s, 100 Hz | no endless BUSY: the stream keeps flowing with counted `SAMPLE_EVICTED` (P0-03) |
| T42 [T13] | Ctrl+C or `kill -TERM` to cg_replay, cg_monitor and run_qnx.sh in each phase (start, data, FLUSH, validate); send a second signal during cleanup | no hang; one cleanup; replay INTERRUPTED; monitor summary written; no child left |
| T37 [T12] | fill the log file system (a small RAM disk) | the monitor stops with `io_error`; both statuses INCOMPLETE; `run_status` INCOMPLETE |
| T38 | a scenario that produces more events between two drains than the 16384-event ring holds | `log_events_dropped > 0` → INCOMPLETE |
| T39 | a slow disk (a throttled device or a busy NFS mount) | `drain_ns_max`, `drain_over_budget` and the tick lag show the effect; the run ends within the supervisor limits |
| T40 | FLUSH during a slow drain | FLUSH_ACK only after the barrier; `LOGS_DRAINED` true only if the drain succeeded |
| T11 (Q) | a client that sends a malformed FRAME_BATCH (wrong `total_bytes`, or `request_id` 0) | `MsgError(EINVAL)`; the monitor keeps running |
| T36 (Q) | a resend of a committed `request_id` (a test client) | `DUPLICATE`, nothing ingested, `duplicate_requests` > 0 |
| SHUT | build with `DEMO_SHUTDOWN=1`; `--shutdown` from the session owner, then from a second client | owner: accepted; other client: FORBIDDEN |
| T29 | not inducible without fault injection in the clock: check the code path only | a clock failure → `clock_errors`, status ERROR |

## 5. Benchmark matrix (T45, T46; only after section 4 passes)

```sh
PLATFORM=qemu-x86_64 LOAD_LABEL=idle REPS=3 sh scripts/run_qnx_bench.sh b1
# copy /tmp/chronogate_runs/b1* back to the host if the target has no python3:
python3 tools/bench_summary.py b1.index.csv b1 b1.summary.csv
python3 tools/plot_metrics.py /tmp/chronogate_runs/b1-demo-b8-r1 --mode qnx --out plots_b1
```

* **The matrix.** Normal, demo and flood (`-x 0`, IPC only) × batch sizes 1, 8, 16 and 32 × REPS. Every run goes into `b1.index.csv`, failures and timeouts included. The summary takes metrics only from VERIFIED reports.
* **What to measure**, separately:
  * IPC RTT (OK and BUSY apart);
  * `handler_ns`;
  * `core_ns`;
  * tick lag (`tick_interval_max_ns`, `late_ticks`);
  * the log drain (`drain_ns_max`, the histogram, `drain_over_budget` against `[monitor] drain_budget`);
  * queue depth and pending windows;
  * throughput;
  * accepted, rejected and dropped frames;
  * CPU and RAM (`pidin`, `hogs`).

  Also record the clock resolution (`clock_getres`) and the cost of a clock read.
* **Reporting.** For each distribution report N, min, p50, p95, p99 and max, with units and mode. These are samples: they give no WCET and no deadline guarantee. A flood run says nothing about sensor timing.
* **Load.** Run the matrix idle and under a documented load (`LOAD_LABEL`).
* **Long runs (T46).** A 1-hour run of `config/demo.conf` with a long `duration`, then 6 hours if time allows. Do not claim a long run until its artefacts exist.
* **The writer decision (ADR 0001).** If `drain_over_budget > 0`, or the tick lag follows `drain_ns_max`, implement the writer described there.

## 6. Hackathon gate

The minimum before calling CHRONOGATE a QNX tool:

* sections 1–3 pass;
* T45a and T45b are COMPLETE and VERIFIED;
* T25, T26 and T42 end without an uncontrolled hang;
* section 5 has been measured at least once on one platform.

Until then, present it as a **host-tested prototype**, with no QNX figures.

## 7. Record

| Date | Target | SDP / variant | Source rev | Step / ID | Result | Notes |
|---|---|---|---|---|---|---|
| 2026-12-13 | QEMU 11.1 x86_64, TCG, 2 vCPU, 1 GB; `mkqnximage` image | SDP 8.0.6 / gcc_ntox86_64 (GCC 12.2.0), Windows 11 host | d3d7710 | 1 Build (T41) | PASS | `make -C qnx clean all tests`: no errors, no warnings |
| 2026-12-13 | same | same | d3d7710 | 2 Unit tests (T41) | PASS | 19/19 (`scripts/run_unit_qnx.sh`); the list above names 15, the build has 19 |
| 2026-12-13 | same | same | d3d7710 | 3 Day-1 probe (T27) | PASS | `name_attach` as root without extra abilities; no `_IO_CONNECT` probe line, `ACCEPT_IO_CONNECT=0`; step 3.4 (digest refusal) not run |
| 2026-12-13 | same | same | d3d7710 | T45a `normal.conf` | PASS | COMPLETE, `--verify` VERIFIED, exactly 1 anomaly (`CLOCK_DOMAIN_UNKNOWN`) |
| 2026-12-13 | same | same | d3d7710 | T45b `demo.conf` | PASS | COMPLETE, VERIFIED, 7/7 faults |
| 2026-12-13 | same | same | d3d7710 | T48 repeat d2 | PASS (statuses) | 100/100 windows: same status, reason, evidence, verdict; same 17 event types; `AGE_EXCEEDED` 1 vs 3 (emulated timing) |
| 2026-12-13 | same | same | d3d7710 | Episodes + use cases | 5 AS EXPECTED, vibration DIFFERS | host window counts in all six; vibration: 37,809 `AGE_EXCEEDED` vs 128 (emulator too slow for 37,810 frames/s) |
| 2026-12-13 | same | same | 64659d1 | Avionics arbiter (`qnx/cg_arbiter`) | PASS | built without warnings; `test_arbiter` 317/317 on the target; `target_check.sh`: resource manager and line process byte-identical on 30,001 frames, 0 mismatches against the reference model (`arbiter/summary.txt`); no timing claim |
| 2026-12-13 | same | same | 005bdb4 (before the fixes) | first attempts | FAIL | `run_qnx.sh` `"$@"` under `set -u`; `cg_replay` without the client automaton: both fixed in d3d7710 (`docs/qnx_qemu_run.md`) |
| 2026-12-15 | QEMU 11.1 x86_64, TCG, 2 vCPU, 1 GB | SDP 8.0.6 / gcc_ntox86_64 | 68149533 + supervisor of CG-101 | T28 (`replay_kill` ×10) | PARTIAL | INCOMPLETE every time, `CLIENT_DISCONNECTED` logged, no PASS after it, monitor kept serving; no window was open at the disconnect, so reason DISCONNECT not observed (`docs/fault_campaign.md`) |
| 2026-12-15 | same | same | same | T26 (`monitor_stop` ×10) | PASS | 9/10 REPLY-blocked: the client survives SIGKILL until the monitor is stopped (semantics confirmed); `run_qnx.sh` now retries it after the monitor → TIMEOUT, no leftovers. 1/10 SEND-blocked: client IPC timeout, `UNKNOWN_OUTCOME` (T25 behaviour) |

## Swiss Clock R2 — additional blocked target gates

* Copy `cg_monotime` with the three existing programs; verify monotonic helper exit/output and supervisor phase limits on QNX. Calendar changes must not alter time budgets. Polling and cleanup grace are explicitly not hard real-time.
* Re-run `test_swiss` on QNX, including retention protection, deadline -1/0/+1 ns, mixed-batch reservations and delayed references after retention.
* Compare an actual timer-delayed run with host fixtures. Do not count a matching result obtained after the exclusive receive deadline.
* Run Python analysis on the host if Python is absent on target; `ANALYZE=0` records unanalysed cells. For long runs use smaller independent segments until streaming analysis exists.
* Verify slow-disk and REPLY-blocked cases before deciding on a writer thread or a dispatcher/worker architecture. These gates remain BLOCKED.
