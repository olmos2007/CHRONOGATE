# Offline log advisor: `tools/log_advisor.py` (experimental)

An adaptive state model over run-level quantities, with an explicit goal and an explained verdict for
each time bin. It reads a sealed run after the fact. It is **not** part of the monitor or the arbiter:
it never changes a window verdict, the arbiter never reads it, and nothing on the QNX build or run path
calls it. It needs Python 3 and numpy.

```sh
# with a normal run of the same configuration as calibration (recommended)
python3 tools/log_advisor.py RUN --mode qnx --calibration NORMAL_RUN [--json advisor.json]
# without one: the first 15 bins of the run itself calibrate the model (weaker, and said in the output)
python3 tools/log_advisor.py RUN --mode host
# measured physical telemetry beside the run and the calibration run (CSV, see below)
python3 tools/log_advisor.py RUN --mode qnx --calibration NORMAL_RUN \
    --physical RUN_TELEMETRY.csv --calibration-physical NORMAL_TELEMETRY.csv
# a further declared operating mode (repeatable), and an operator's acceptance of a new regime at 6.5 s
python3 tools/log_advisor.py RUN --mode qnx --calibration NORMAL_RUN --operating-mode HIGH_LOAD_RUN \
    --accept-regime-at 6.5
# other options: --bin 100ms, --warmup N, --min-bins N, --regime-after N, --goal NAME=VALUE, --steps,
# --allow-unclean-calibration
python3 tests/tools/test_log_advisor.py           # its test: a step of the Linux workflow, not in CTest
```

## The quantities

The run's time axis (the monitor's arrival time) is cut into bins, by default the longest reference
period of any group, so about one window per group per bin. A quantity with nothing to measure in a bin
(no window closed, no batch) is missing, not zero. The last, partial bin is left out.

| Foundation | Measured per bin | From |
|---|---|---|
| physics (Физика, энергия) | **proxy**: monitor core CPU time per offered frame, µs. No energy is measured. | `batches.csv` `core_ns`, `frames` |
| time (Время, шаг) | median skew of the windows closed in the bin, ms | `windows.csv` `skew_ns` |
| signal (Сигнал, поток) | accepted frames per second | `ACCEPT` events |
| technology (Технология, КПД) | accepted / offered frames over all batch attempts (BUSY attempts count as offered) | `batches.csv` |
| algorithm (Алгоритм, сходимость) | share of closed windows with a decided verdict (PASS or FAIL) | `windows.csv` `verdict` |
| environment (Среда, поле) | largest frame age as a share of its source's `max_age` | events with `age_ns` |
| process (Процесс, отклик) | median verdict latency: window close minus reference time, ms | `windows.csv` |

Default goals: technology = 1 (every offered frame accepted) and algorithm = 1 (every window decided).
`--goal NAME=VALUE` sets others in raw units.

### Physics: a proxy, unless power is measured

Without telemetry, "physics" is the time the monitor's core spends per frame. That is a computing cost,
not a physical measurement, and every report says so (`physics_source`).

`--physical FILE` adds measured telemetry. The file is a CSV with a time column and numeric columns:

* `t_ns` (the monitor's clock, comparable to `arrival_ns`) or `t_s` (seconds from the run's first
  arrival);
* `power_w` (mean of the bin), `energy_j` (a cumulative counter; the bin's mean power is its increase
  over the elapsed time), `temp_*` (the bin's maximum), and any other numeric column (the bin's mean);
* an empty cell is missing. Time must be finite and non-decreasing; anything else is refused.

With a power column (`power_w`, else the power from `energy_j`), the physics foundation becomes the
measured mean power. The CPU proxy is kept as `compute`, and every other column is added as
`phys:<name>`. The calibration run then needs the same telemetry (`--calibration-physical`), with the
same columns.

**No committed run has a power meter.** The telemetry in the test is synthetic and labelled so: 12 W
with 0.15 W noise and 45 °C with 0.1 °C noise, a sample every 10 ms, beside the real QNX runs.

## The model

**Core (`AdaptiveCore`).** It knows nothing about goals or verdicts.

* Each quantity is normalised by a robust centre and scale (median, 1.4826 × MAD) with a floor: 5 % of
  the centre (1 % for measured telemetry), an absolute minimum per quantity, and for the frame rate the
  Poisson spread √(frames per bin) / bin.
* The model is z_t = A [z_{t−1}; 1] + e_t. A is estimated by recursive least squares with forgetting
  factor 0.95.
* The surprise is the squared Mahalanobis distance d² of the innovation, computed over the observed
  quantities only, so the chi-square degrees of freedom equal the number observed. It is computed with
  `solve`, never an explicit inverse.
* S is the innovation covariance: exponentially weighted (0.99), shrunk 30 % towards its diagonal,
  eigenvalues floored. The innovation is divided by √(1 + φᵀPφ), so the uncertainty of A itself is
  counted.

**Gate.** A step with d² above the chi-square 0.999 quantile updates neither A nor S. The next
prediction starts from the model's own prediction, not from the outlier. A short fault is not learned,
and the return to normal is predicted instead of flagged.

### No silent new normal

An adaptive model can learn a lasting fault until it looks normal. Two mechanisms keep that from
happening, and only an operator can make a new baseline.

**Abrupt, persistent change: SHIFTED.**

* After `--regime-after` gated bins in a row (default 2 s), the working model re-anchors to the new
  level (the constant column becomes (I − A_z) z) and keeps its learned dynamics (REGIME_SHIFT). This
  lets it see further changes inside the new regime.
* The core is then **shifted**: no baseline describes the state. Every bin is SHIFTED, an alarm, with
  the quantities that are away from the nearest baseline, until a bin fits a baseline again.
* Each baseline keeps its own prediction chain. When a bin fits the calibrated baseline (d² below its
  0.95 quantile), its model is restored (RECOVERED).

**Slow change: BASELINE_DRIFT.** A slow ramp never surprises the working model: each step is close to
its prediction, so the gate never closes and the model follows. The level is therefore watched as well:

* an exponential average (α = 0.2) of the accepted bins, with refused outliers left out and each bin
  clipped to 6 spreads, so one odd value cannot trip it;
* compared with the baseline's own level: the mean and spread of its calibration bins, normalised
  (mean and standard deviation, not median and MAD, because a quantity that alternates between two
  values has a MAD of 0);
* more than 3 spreads away is BASELINE_DRIFT, an alarm, until the level is back or an operator accepts
  it.

The CPU proxy's level is not watched, only its dynamics: on the committed QEMU runs its median moves by
up to half its range between normal runs and within one (52 µs in the first half of the 12-14 normal
run, 82 µs in the second), because it depends on the emulator host's load and caches.

**Declared operating modes.** `--operating-mode RUN` calibrates a further normal run (same sources,
same quantities, same normalisation) as another baseline. A bin that the working model cannot explain
but that fits a declared mode switches to it (MODE_CHANGE), and the bins in that mode are calm.

**Operator acceptance.** `--accept-regime-at SECONDS` records a decision: the shifted or drifted
regime in force at that time becomes a new baseline (named "accepted at … s"). Nothing else adds a
baseline. A request when nothing is shifted is reported and does nothing.

### Calibration guard

The model is never calibrated on a damaged state. Calibration is refused (exit 2) when its bins show:

* any FAIL or INDETERMINATE window;
* refused frames (technology below 1: BUSY or rejected);
* a data-integrity event (DUPLICATE, SEQ_AMBIGUOUS, FUTURE_TIMESTAMP, UNKNOWN_SOURCE, INVALID_FRAME,
  CLOCK_DOMAIN_MISMATCH);
* for a calibration run, non-stationarity: its second half, analysed against a model of its first
  half, has an incident.

The same checks apply to every `--operating-mode` run. `--allow-unclean-calibration` forces it, and the
report then says FORCED with every reason.

**Calibration.**

* `--calibration` takes a normal run with the same sources (name, clock domain, rate), else the run is
  refused. Without it, the first `--warmup` bins of the run are used.
* The centre and scale come from it. A comes from ridge regression towards 0.5·I. S is estimated from
  its residuals. P is set to the RLS steady state for this forgetting factor.

**Advisor (`ExplainableAdvisor`).** It holds the goals and the alarm levels and reports two axes side
by side, so neither hides the other:

| Axis | Values | Rule |
|---|---|---|
| dynamics | OK / WARNING / CRITICAL | d² against the chi-square 0.95 and 0.999 quantiles for the observed dof |
| goal | MET / MISSED / NONE | MET iff every quantity with a goal is within 1.5 σ of it (max norm) |

The goal axis uses the max norm, so a per-quantity reason and the axis can never disagree.

One verdict per bin, by precedence:

INVALID_INPUT, INIT, WARMUP, RECOVERED, MODE_CHANGE, REGIME_SHIFT, CRITICAL_ANOMALY, SHIFTED,
BASELINE_DRIFT, WARNING_DRIFT, ADAPTING, GOAL_MISSED, OK.

Each verdict carries:

* the quantities with the largest share of d² (contribution e_i (S⁻¹e)_i, which sums to d²), or, for
  BASELINE_DRIFT, the quantities whose level moved;
* every goal deviation;
* the missing quantities.

**Incidents.** CRITICAL_ANOMALY, REGIME_SHIFT, SHIFTED and BASELINE_DRIFT are alarms. At least
`--min-bins` (default 2) alarm bins, with at most two calm bins between them, form an incident. A
single alarm bin is listed as an isolated alarm. Each incident gives:

* its span, peak d², and phases (acute, shifted, drift);
* the quantities most often named;
* the lasting difference that was not accepted as normal: each quantity whose median in the shifted or
  drifted bins is more than 3 σ from the calibrated centre;
* how it ended: back to the calibrated baseline, in a declared mode, or still open at the end of the
  run;
* the arbiter's window verdicts in the same span (if they are all PASS, the change was outside the
  verdicts);
* six cause hypotheses (below);
* for synthetic runs, the faults from the scenario's `[fault]` sections that lie nearby. On QNX they are
  mapped to arrival time through `ipc.csv`.

### Cause hypotheses

The review asked that a change be told apart as a change of operating mode, natural ageing, a fault,
data corruption, a sensor error, or a change of the environment. The advisor cannot know the cause. For
each incident it reports what the evidence in the logs is consistent with: CONSISTENT, NOT_SUPPORTED or
UNKNOWN, each with its evidence. Several can be consistent at once.

| Hypothesis | CONSISTENT when | Evidence used |
|---|---|---|
| operating mode change | never from the logs alone; NOT_SUPPORTED when declared modes exist and none fits | `--operating-mode` |
| gradual drift or ageing | the leading quantity follows a ramp better than a step (half the squared error or less), and the ramp began 3 or more bins before the alarm | values before and inside the incident |
| fault in the monitored system or its transport | the span has contract consequences: FAIL, INDETERMINATE or BUSY | windows, batches |
| data corruption | integrity events in the span | DUPLICATE, SEQ_AMBIGUOUS, FUTURE_TIMESTAMP, UNKNOWN_SOURCE, INVALID_FRAME, CLOCK_DOMAIN_MISMATCH |
| error of one sensor or its link | 70 % or more of the source-level evidence names one source (its anomaly events, or its frame age moving); or only one measured channel moved | events, `age_ns`, telemetry |
| change of the environment | the frame age moved the same way for two or more sources; or a measured temperature moved, unless it jumped within a bin while power stayed steady (thermal inertia makes that a sensor's signature) | `age_ns`, telemetry |

A ramp that starts at the alarm is reported as a fast ramp, not ageing: a silent source's age and a
growing backlog look like that. A run of seconds cannot show ageing over hours, and the report says so.

**Said plainly.** These are heuristics and the output is statistical, not proven.

* Clipping P's eigenvalues to [10⁻³, 10] keeps the adaptation from stalling or exploding, but it is a
  heuristic, and it costs RLS its optimality. No bound is proven here.
* Flooring S keeps a quantity that never moved from making its first small move infinitely surprising.
* Updating only the observed outputs with a shared P is the usual multi-output approximation.
* The chi-square levels assume Gaussian innovations. The emulator's timing is not Gaussian (below).
* When a quantity that never moved does move, d² reaches 10⁴ to 10⁶. That only means "far".
* The level watch's α = 0.2 and 3 spreads are chosen, not derived. They were checked on the 30 normal
  pairs below (no incident).
* With one temperature sensor, a slowly drifting sensor and a slowly warming environment look the same.
  Both stay CONSISTENT; a second sensor would separate them.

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
run, and the calibration guard passed all 30 (CLEAN). The isolated alarms come mostly from age, latency
and CPU time, which jitter under QEMU's software emulation. That jitter is why an incident needs two
bins.

**Faults.** Each cell lists, for the three passes in order: the injected faults inside an incident,
the incidents not near any fault, and the lead of the first incident over the first FAIL or
INDETERMINATE window.

| Scenario | 12-13 qemu | 12-13 full pass | 12-14 catch-up |
|---|---|---|---|
| `clock_offset` (GPS stamps 25 ms late, 2–4 s) | 1/1, 0 other, lead 0.1 s | 1/1, 0, 0.1 s | 1/1, 0, 0.1 s |
| `lost_candidate` (GPS held 400 ms, 3–5 s) | 1/1, 2 other, 0.9 s | 1/1, 0, 0.4 s | 1/1, 0, 0.5 s |
| `distributed_nodes` (node C away 2 s, back rebooted) | 2/2, 0, 0 s | 2/2, 1, 0 s | 2/2, 0, 0 s |
| `microgrid` (PMU lost from 2 s, PV clock −15 ms 3–4 s) | 2/2, 0, 0.2 s | 2/2, 0, 0.2 s | 2/2, 0, 0.2 s |
| `vibration` (25 ms burst loss, 10 ms late acoustic samples) | one drift incident, the whole run | the same | the same |

**Hypotheses on these runs** (12-14 pass; the others agree):

| Scenario | Onset | Consistent with |
|---|---|---|
| `clock_offset` | abrupt | fault (19 FAIL windows); error of one sensor: GPS, 100 % of the evidence. Environment NOT_SUPPORTED (only GPS's age moved). |
| `lost_candidate` | fast ramp (age from 3.0 s) | fault (17 INDETERMINATE windows, BUSY); environment (the age of IMU, RADAR and GPS rose together). Ageing NOT_SUPPORTED; no single sensor (the evidence is spread a third each). |
| `distributed_nodes` | abrupt | fault (41 INDETERMINATE); error of one sensor: NODE_C_ARM, 100 %. |
| `microgrid` | fast ramp (time from 2.0 s) | fault (10 FAIL, 35 INDETERMINATE); error of one sensor: GRID_PMU, 100 %. Still shifted at the end of the run, correctly: the PMU never returns. |
| `vibration` | gradual (age rising 12 bins before the first alarm) | gradual drift; fault (3 INDETERMINATE); environment (the age of ACCEL_BEARING and ACOUSTIC rose together). |

Data corruption is NOT_SUPPORTED everywhere: no integrity event, and the run files match their
manifests.

What this shows:

* **All 19 injected faults outside `vibration` are found, in all three passes, with no false
  incident on the normal runs.**
* **`vibration` is a slow degradation that the first version accepted as normal.** In every pass, the
  frame age of all three sources grows linearly through the run, by about 0.7 s per second: in the
  12-14 pass the median ACOUSTIC age is 162 ms in the first half second and 2,238 ms after 3 s, against
  a `max_age` of 5 ms. Without the level watch, the adaptive model follows this and reports 160 OK bins
  out of 164 (12-14 pass) or 390 of 448 (12-13 pass). With it, the whole run from about 0.55 s is one
  BASELINE_DRIFT incident, still open at the end and classified as gradual. The two injected faults
  happen inside it and are not separated from it. This is the stream lateness the review lists as a
  separate task.
* **`clock_offset`.** The incident covers 19 of the 20 FAIL windows and names time (skew 2 → 23 ms)
  together with age and latency. After the fault it is shifted for one bin, then back to the
  calibrated baseline at 4.1 s.
* **`lost_candidate`.** The first incident comes 0.4 to 0.5 s before the first INDETERMINATE window,
  and the arbiter's verdicts do not show what it sees: at 3.1 s technology (accepted share of offered
  frames) falls to about 0.8 and later to 0.49, because the held-back GPS frames keep windows open and
  the monitor answers BUSY. In the 12-14 pass the run stays SHIFTED to its end: environment 0.73 against
  a baseline of 0.41.
* **The first QEMU pass is the noisiest.** It has two incidents with only PASS windows, at 6.6 and
  9.2 s, from age and CPU-time jitter.

**Synthetic telemetry beside a real run** (`normal` against `n1`, from the test):

| Injected into the telemetry | Advisor |
|---|---|
| nothing | no incident; physics = measured power, `compute` = CPU proxy |
| +3 W from 2 to 4 s | one incident 2.0–4.0 s led by measured power, every window PASS, back to baseline at 4.0 s; abrupt, not one sensor (meter and energy counter moved together) |
| temperature +0.6 °C/s from 2 s | BASELINE_DRIFT from 4.7 s to the end of the run, gradual, environment consistent. Without the level watch: no incident at all. |
| temperature +4 °C in one step at 5 s | SHIFTED to the end; one sensor consistent, environment NOT_SUPPORTED (a jump within a bin with steady power) |

**Host runs.** `normal` with seed 7 against seed 42 has no incident. `clock_offset` has one incident,
2.0 to 4.1 s (shifted for its last bin), naming GPS, and is back to baseline at 4.1 s.

## What it is for

The advisor is for reading logs after a run, on the host. It looks at the quantities the contract does
not judge:

* backpressure (technology);
* throughput (signal);
* monitor CPU per frame (the physics proxy), or measured power and temperature when they are given;
* age-budget use (environment);
* verdict latency (process).

It puts them next to the verdicts with a reason and a list of hypotheses. It is not a monitor, and
Python with numpy does not belong on the QNX real-time path. Bringing it onto the target would need a C
port of the core, with fixed bins and no allocation. That is not planned before the submission.

Not done here, and out of this tool's reach: a physically based multi-mode engine model, a quantified
uncertainty for each estimate, a check on independent aviation data, and remaining-life forecasting.
