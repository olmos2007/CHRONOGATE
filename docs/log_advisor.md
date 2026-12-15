# Offline log advisor: `tools/log_advisor.py` (experimental)

An adaptive state model over seven run-level quantities, with an explicit goal and an explained verdict
for each time bin. It reads a sealed run after the fact. It is **not** part of the monitor or the arbiter:
it never changes a window verdict, the arbiter never reads it, and nothing on the QNX build or run path
calls it. It needs Python 3 and numpy.

```sh
# with a normal run of the same configuration as calibration (recommended)
python3 tools/log_advisor.py RUN --mode qnx --calibration NORMAL_RUN [--json advisor.json]
# without one: the first 15 bins of the run itself calibrate the model (weaker, and said in the output)
python3 tools/log_advisor.py RUN --mode host
# options: --bin 100ms, --warmup N, --min-bins N, --regime-after N, --goal NAME=VALUE, --steps
python3 tests/tools/test_log_advisor.py           # its test: a step of the Linux workflow, not in CTest
```

## The seven quantities

The run's time axis (the monitor's arrival time) is cut into bins, by default the longest reference
period of any group, so about one window per group per bin. A quantity with nothing to measure in a bin
(no window closed, no batch) is missing, not zero. The last, partial bin is left out.

| Foundation | Measured per bin | From |
|---|---|---|
| physics (Физика, энергия) | monitor core CPU time per offered frame, µs | `batches.csv` `core_ns`, `frames` |
| time (Время, шаг) | median skew of the windows closed in the bin, ms | `windows.csv` `skew_ns` |
| signal (Сигнал, поток) | accepted frames per second | `ACCEPT` events |
| technology (Технология, КПД) | accepted / offered frames over all batch attempts (BUSY attempts count as offered) | `batches.csv` |
| algorithm (Алгоритм, сходимость) | share of closed windows with a decided verdict (PASS or FAIL) | `windows.csv` `verdict` |
| environment (Среда, поле) | largest frame age as a share of its source's `max_age` | events with `age_ns` |
| process (Процесс, отклик) | median verdict latency: window close minus reference time, ms | `windows.csv` |

Default goals: technology = 1 (every offered frame accepted) and algorithm = 1 (every window decided).
`--goal NAME=VALUE` sets others in raw units.

## The model

**Core (`AdaptiveCore`).** It knows nothing about goals or verdicts.

* Each quantity is normalised by a robust centre and scale (median, 1.4826 × MAD) with a floor: 5 % of
  the centre, an absolute minimum per quantity, and for the frame rate the Poisson spread
  √(frames per bin) / bin.
* The model is z_t = A [z_{t−1}; 1] + e_t. A is estimated by recursive least squares with forgetting
  factor 0.95.
* The surprise is the squared Mahalanobis distance d² of the innovation, computed over the observed
  quantities only, so the chi-square degrees of freedom equal the number observed. It is computed
  with `solve`, never an explicit inverse.
* S is the innovation covariance: exponentially weighted (0.99), shrunk 30 % towards its diagonal,
  eigenvalues floored. The innovation is divided by √(1 + φᵀPφ), so the uncertainty of A itself is
  counted.

**Gate.** A step with d² above the chi-square 0.999 quantile updates neither A nor S. The next
prediction starts from the model's own prediction, not from the outlier. A short fault is not
learned, and the return to normal is predicted instead of flagged.

**Regime shift and recovery.**

* After `--regime-after` gated bins in a row (default 2 s), the change is accepted as a new regime.
  The level is re-anchored (the constant column becomes (I − A_z) z) and the learned dynamics are
  kept. The model then adapts without the gate for as many bins (ADAPTING).
* While shifted, the calibrated baseline keeps its own prediction. As soon as a bin fits the baseline
  (d² below its 0.95 quantile), the baseline model is restored (RECOVERED).

**Calibration.**

* `--calibration` takes a normal run with the same sources (name, clock domain, rate), else the run is
  refused. Without it, the first `--warmup` bins of the run are used.
* The centre and scale come from it. A comes from ridge regression towards 0.5·I. S is estimated from
  its residuals. P is set to the RLS steady state for this forgetting factor.

**Advisor (`ExplainableAdvisor`).** It holds the goals and the alarm levels and reports two axes
side by side, so neither hides the other:

| Axis | Values | Rule |
|---|---|---|
| dynamics | OK / WARNING / CRITICAL | d² against the chi-square 0.95 and 0.999 quantiles for the observed dof |
| goal | MET / MISSED / NONE | MET iff every quantity with a goal is within 1.5 σ of it (max norm) |

The goal axis uses the max norm, so a per-quantity reason and the axis can never disagree.

One verdict per bin, by precedence:

INVALID_INPUT, INIT, WARMUP, CRITICAL_ANOMALY, REGIME_SHIFT, RECOVERED, WARNING_DRIFT, ADAPTING,
GOAL_MISSED, OK.

Each verdict carries:

* the quantities with the largest share of d² (contribution e_i (S⁻¹e)_i, which sums to d²);
* every goal deviation;
* the missing quantities.

**Incidents.** At least `--min-bins` (default 2) consecutive CRITICAL_ANOMALY or REGIME_SHIFT bins
form an incident. A single alarm bin is listed as an isolated alarm, not an incident. Each incident
gives:

* its span and peak d²;
* the quantities most often named;
* the arbiter's window verdicts in the same span (if they are all PASS, the change was outside the
  verdicts);
* the time it was back to baseline;
* for synthetic runs, the faults from the scenario's `[fault]` sections that lie nearby. On QNX they
  are mapped to arrival time through `ipc.csv`.

**Said plainly.** These are heuristics and the output is statistical, not proven.

* Clipping P's eigenvalues to [10⁻³, 10] keeps the adaptation from stalling or exploding, but it is
  a heuristic, and it costs RLS its optimality. No bound is proven here.
* Flooring S keeps a quantity that never moved from making its first small move infinitely
  surprising.
* Updating only the observed outputs with a shared P is the usual multi-output approximation.
* The chi-square levels assume Gaussian innovations. The emulator's timing is not Gaussian (below).
* When a quantity that never moved does move, d² reaches 10⁴ to 10⁶. That only means "far".

## Results on the committed QNX runs

These are QNX 8.0 runs in QEMU from three passes:

* `docs/qnx_evidence/2026-12-13_qemu_x86_64/`
* `docs/qnx_evidence/2026-12-13_full_pass/`
* `docs/qnx_evidence/2026-12-14_catch_up/`

Each pass has six episodes plus the gate run `n1`, which has the normal configuration. The scenarios
and faults are synthetic, so the true fault spans are known. Fault runs were self-calibrated on their
first 15 bins.

**False alarms.** The six normal runs were each analysed against each of the other five as
calibration, 30 pairs of 10 s each. Result: 0 incidents and 27 isolated one-bin alarms, about 0.9 per
run. The isolated alarms come mostly from age, latency and CPU time, which jitter under QEMU's
software emulation. That jitter is why an incident needs two bins.

**Faults.** Each cell lists, for the three passes in order:

* the injected faults inside an incident;
* the incidents not near any fault;
* the lead of the first incident over the first FAIL or INDETERMINATE window.

| Scenario | 12-13 qemu | 12-13 full pass | 12-14 catch-up |
|---|---|---|---|
| `clock_offset` (GPS stamps 25 ms late, 2–4 s) | 1/1, 0 other, lead 0.1 s | 1/1, 0, 0.1 s | 1/1, 0, 0.1 s |
| `lost_candidate` (GPS held 400 ms, 3–5 s) | 1/1, 3 other | 1/1, 0, 0.4 s | 1/1, 0, 0.5 s |
| `distributed_nodes` (node C away 2 s, back rebooted) | 2/2, 0, 0 s | 2/2, 1, 0 s | 2/2, 0, 0 s |
| `microgrid` (PMU lost from 2 s, PV clock −15 ms 3–4 s) | 2/2, 0, 0.2 s | 2/2, 0, 0.2 s | 2/2, 0, 0.2 s |
| `vibration` (25 ms burst loss, 10 ms late acoustic samples) | 0/2, 47 isolated | 0/2, 49 isolated | 1/2, 0 |

What this shows:

* **All 19 injected faults outside `vibration` are found, in all three passes.**
* **`clock_offset`.** The incident covers 19 of the 20 FAIL windows. The 20th closes in the next
  bin, where the model is adapting after accepting the change as a regime at 2 s. The incident names
  time (skew 2 → 23 ms) together with age and latency, and the advisor is back to the calibrated
  baseline 0.1 s after the fault ends. Against the `n1` calibration, the `normal` run has no incident
  and `clock_offset` has one.
* **`lost_candidate`.** The first incident comes 0.4 to 0.5 s before the first INDETERMINATE window,
  and the arbiter's verdicts do not show what it sees:
  * at 3.1 s, technology (accepted share of offered frames) falls to about 0.8 and later to 0.49:
    the held-back GPS frames keep windows open, and the monitor answers BUSY;
  * the first INDETERMINATE window closes at 3.5 s.
* **The first QEMU pass is the noisiest.** It has three incidents with only PASS windows, at 2.6,
  6.6 and 9.2 s, from age and CPU-time jitter.
* **`vibration` without catch-up batching** sends one IPC round trip per frame. On the emulator every
  frame then arrives late (`docs/qnx_qemu_run.md`), and the advisor reports that as about 48 isolated
  alarms, missing both faults.
* **`vibration` with catch-up**:
  * the burst loss is found in the same bins as its two INDETERMINATE windows;
  * the 10 ms acoustic delay is only an isolated alarm, because it is shorter than one 20 ms bin.

**Host runs.** `normal` with seed 7 against seed 42 has no incident. `clock_offset` has one incident,
2.0 to 4.0 s, and is back to baseline at 4.1 s.

## What it is for

The advisor is for reading logs after a run, on the host. It looks at the quantities the contract
does not judge:

* backpressure (technology);
* throughput (signal);
* monitor CPU per frame (physics);
* age-budget use (environment);
* verdict latency (process).

It puts them next to the verdicts with a reason. It is not a monitor, and Python with numpy does not
belong on the QNX real-time path. Bringing it onto the target would need a C port of the core, with
fixed bins and no allocation. That is not planned before the submission.
