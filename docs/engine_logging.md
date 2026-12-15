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
