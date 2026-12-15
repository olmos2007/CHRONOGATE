# Engine diagnostics and QNX logging • 15 December 2026

## Reproduce

Build with QNX SDP 8.0, qcc and `make -C qnx all tests`. Follow the target layout in the README.
Run the following on QNX 8.0 from the project directory. Use new run IDs for repeat tests.

```sh
MONITOR_ARGS="--profile" sh scripts/run_qnx.sh sync config/usecases/vibration.conf
MONITOR_ARGS="--async-log --profile" sh scripts/run_qnx.sh async config/usecases/vibration.conf
MONITOR_ARGS="--async-log --profile" sh scripts/run_qnx.sh twin config/avionics/twin.conf
sh scripts/run_unit_qnx.sh
```

Copy the run directories to the host. For a twin directory named `twin` run

```sh
python3 tests/tools/test_twin_health.py
python3 tools/avionics_sim.py twin twin --mode qnx -o twin.json
```

The Python host creates synthetic sensor values and runs the twin. QNX supplies the timing decisions.
Use `scripts/avionics.sh` for a separate host-only experiment. The offline demo and original video use
the earlier calibration. The same input can produce different alarm times with the new detector.

## Reading the result

The first ten seconds are calibration. At 20 Hz the model expects 200 opportunities and requires at
least 120 valid observations. The fit uses pairs at most 100 ms apart whose N1 changes by at most
7 percentage points per second. At least 60 stable samples are required. Median absolute deviation
(MAD) filters isolated outliers. At least 50 samples and 85% of stable samples must remain, spanning
at least six seconds. Early and late stable segments each need at least 12 observations.

Fuel coefficient and temperature offset must stay within [2350,2450] and ±5 °C respectively.
Early-to-late median shifts above 36 or 4 °C trigger rejection. MAD above 22 or 2.5 °C also rejects.
These are heuristics for the synthetic engine. Small pre-existing faults inside those bounds can
still be absorbed into the baseline. A rejected fit emits null coefficients and suppresses diagnosis.
A new run is needed to calibrate again. The calibration trace uses prior coefficients until validation.

The detector rejects non-finite inputs, invalid timestamps, oversampling, and speeds outside 20–110%.
Time gaps over 250 ms reset accumulated residuals on the next accepted observation. Shorter gaps
contribute at most one sample. Bounded CUSUM increments reduce isolated spikes. The first threshold
crossing warns on either channel. Both channels must cross their thresholds and agree on excess
fuel and temperature over the last 20 accepted observations for a degradation indication.
A discrepancy above 0.015 between the median excess estimates flags channel disagreement.
The loss estimate inverts the simulator's efficiency law. It cannot identify a failed component.
No independent engine data or aircraft performance validation is implied.

## Logging and profiling

The default is synchronous. With `--async-log` the monitor reserves one extra page before serving
(2,851,088 bytes including worker state on this build). The existing producer page stays preallocated.
The monitor hands off complete records after the reply. A single worker owns CSV writes during a drain.
The producer defers handoff when the worker is busy and waits at half capacity or at a barrier.
This is bounded buffering with backpressure. A single burst can still overflow a page.
Existing per-stream drop counters make those runs INCOMPLETE. A write error is latched. FLUSH waits
for both pages and fflush before reporting success. Shutdown joins the worker before file close.
A successful flush alone gives no power-loss guarantee. The optional fsync still runs at close.

### Bounded waits for the writer (CG-104)

Every wait of the receive thread for the worker is bounded by `--log-wait-budget DURATION` (default
10 s, `0` = no limit, the former behaviour). The deadline is on `CLOCK_MONOTONIC`. When a wait runs out
the monitor hands nothing over, keeps the rows in its own page, skips the stream barrier (the worker
may still own the streams), latches `ETIMEDOUT` and stops serving with stop reason `log_timeout`: the
run is INCOMPLETE and a FLUSH is never acknowledged as drained. At shutdown the worker gets the same
budget to finish; if it is still blocked in I/O it is not joined or cancelled. The monitor then leaves
the worker's page and the log streams alone, writes `server_summary.json` (INCOMPLETE, `log_close_ok`
false) and exits with `_exit(1)`, so the supervisor sees the failure instead of a hang.

Checked on QNX 8.0 in QEMU with `tests/qnx/log_hang.sh`: `events.csv` is a FIFO whose reader is stopped
with SIGSTOP, so the worker really blocks in `write(2)`. A monitor built before this change never
ended (killed after 60 s, no summary); with a 500 ms budget the monitor ended after 7 s with stop
reason `log_timeout`. The unit test `async_log` does the same with a pipe. Evidence:
[`qnx_evidence/2026-12-15_log_budget/`](qnx_evidence/2026-12-15_log_budget/). The synchronous default
writes in the receive thread and has no such bound: a blocked disk there still blocks the monitor.

`--profile` adds aggregate timing to monitor.out. Batch handler time includes core time.
Reply time measures the return from the IPC reply or ring completion. The existing drain histogram
measures time charged to the monitor, including handoff or waiting. Async CSV time runs concurrently.
The worker also reports page counts, deferrals, waits and peak occupancy at submission.
Close time measures cg_log_close including optional fsync. Do not sum overlapping times.
Sealing, host verification and individual inner operations such as formatting and file write calls
are outside this breakdown. Additional worker memory is reported separately from static memory.

## Recorded checks

QNX 8.0 x86_64, QEMU TCG, two virtual CPUs, 1 GiB RAM. The C run checker and the independent
Python reader accepted each vibration run. All six runs had 37,810 accepted frames, 47 PASS,
zero FAIL, three INDETERMINATE and zero logged drops across events, batches and windows.
Age is from ACCEPT records. P99 uses Python statistics.quantiles with the exclusive method.

| Order | Mode | AGE_EXCEEDED | Median age ms | P99 age ms | Monitor drain total ms |
|---|---|---:|---:|---:|---:|
| 1 | sync | 37810 | 81.70 | 123.34 | 399.60 |
| 2 | async | 33144 | 21.37 | 61.09 | 121.96 |
| 3 | async2 | 1995 | 0.48 | 16.34 | 148.84 |
| 4 | sync2 | 3935 | 0.44 | 18.12 | 162.36 |
| 5 | sync3 | 1602 | 0.44 | 13.49 | 158.48 |
| 6 | async3 | 814 | 0.43 | 9.19 | 144.22 |

The host reference has 128 age violations. The guest missed that target in every run.
The variation is too high for a speedup claim. These are emulator observations only.

A fresh async twin run produced 1,040 PASS and 160 INDETERMINATE. The gated twin retained
132 of 200 calibration observations and reset twice. The latest-value comparator first alarmed
at 12.10 s. The gated warning arrived at 44.65 s and the two-channel indication at 44.70 s
in event time. Efficiency starts falling at 40 s. Neither time measures end-to-end latency.
22 target unit binaries and seven Python test methods passed. The QNX test includes
20,000 handoffs attempted, an overflow of three batch records and a missing output stream.

## Follow-up tests and optional coalescing

Use `MONITOR_ARGS="--coalesce-log --profile" sh scripts/run_qnx.sh c1 config/usecases/vibration.conf`.
This option includes async logging. Small submissions stay in preallocated producer arrays until
128 events, 16 batches, 8 windows, a timer tick or a barrier. A busy writer can still defer normal
handoffs below half capacity. Overflow and barriers use the original accounting and wait path.
The tick is a submission opportunity, not a durability deadline. The default remains synchronous.
The async worker now occupies 2,851,120 bytes on this build. The optional handoff profile measures
page copies, idle checks including waits, and barrier drain/fflush. It excludes initial lock acquisition
and cannot isolate device latency. Worker CSV time overlaps producer work.

Run `python3 tools/vibration_audit.py runs/a1 runs/c1` on copied supervised QNX runs.
The tool matches source, boot and sequence across verified scenario and event files. It separates
AGE_EXCEEDED for the 128 injected acoustic delays from the other late frames. Those other frames
may also be affected indirectly by the injected burst. The first 50 ms use scenario capture offsets.
Normal p99 excludes all deliberately delayed frames. No samples are removed from the verdicts.

QNX 8.0 x86_64 in QEMU TCG, two vCPUs and 1 GiB. Order a1 c1 c2 a2 a3 c3.
All six retained 37,810 frames, 47 PASS, three INDETERMINATE and zero log drops.
All 128 injected delays were late in every run. Each entry below is a separate run.

| Mode | Additional late frames | Monitor drain ms | Writer pages |
|---|---|---|---|
| async (a1–a3) | 236 / 855 / 638 | 140.92 / 130.29 / 125.63 | 3441 / 2871 / 3005 |
| coalesced (c1–c3) | 725 / 1162 / 388 | 32.73 / 31.00 / 29.00 | 392 / 395 / 389 |

Median drain time fell by 76%, but median additional late frames increased from 638 to 725.
Five runs had all additional late frames in the first 50 ms. The sixth had 324 of 388 there.
Do not infer a deadline improvement. Three additional coalesced runs with replay -p 1
(p1–p3) had 8846 / 1836 / 23175 total late frames. An experimental pre-service warmup
(w1–w3 coalesced and x1–x3 async) gave highly variable results and was removed.
These extra nine runs retained the same verdicts and no log drops.

### Synthetic engine checks

At least five one-second blocks must each contain five clean stable observations. Compare
each block median with the mean of all other retained samples. Reject deviations above 36
fuel coefficient units or 4 °C. This is an internal consistency check after global trimming,
not independent validation. The last half-second needs six valid observations before trimming.
Its median must also agree with the fit within the same limits. The diagnostic now requires
20 valid observations spanning at most 1.25 s. CUSUM scores saturate at twice their thresholds
to allow recovery after a prolonged fault. Warnings can still appear without confirmation.

Reanalysis of the previous QNX twin evidence retained 132 observations in seven qualifying
seconds. First gated warning and confirmation were unchanged at 44.65 and 44.70 s.
The thresholds and model are specific to the simulator. The QNX unit suite passed 22/22
and the Python twin suite passed 11/11.

