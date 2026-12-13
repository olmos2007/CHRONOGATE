# Early warning (G1) and holdover forecast (G3): research results moved into tools

Both are **experimental** and live outside the monitor. They never change a window verdict or a guaranteed interval.

## Early warning on latency degradation: `tools/early_warning.py`

Two CUSUM detectors run per source on the monitor's own `age_ns`: one for the mean (two-sided) and one for the spread. They are calibrated on a separate **normal run** of the same configuration; a calibration run with other sources (name, clock domain, declared rate) is refused.

The calibration takes the robust centre and scale (median, 1.4826 × MAD) of each source's age. It then sets thresholds:
- **Bootstrap quantile.** The threshold is a quantile from a block bootstrap of the calibration residuals: 400 change-free series of the analysed run's length, in blocks of 50 frames.
- **False-alarm budget.** The quantile corresponds to `--fa-per-hour` (default 1), converted to a probability for this run's duration and split between the two detectors.
- **Floor.** A threshold is never below the Lorden bound ln(2n/α). This bound holds for Gaussian noise. Without it, a bounded (uniform) jitter gives a bootstrap threshold so small that a slightly shifted centre already crosses it.

Each alarm gives:
- the source, and which detector fired (mean up, mean down, spread up);
- the alarm time;
- the segment, from the estimated start (the last time the statistic was zero) to the alarm;
- the age before and inside the segment;
- the calibration used.

"Spread up" is measured around the calibrated centre, so a mean shift can trigger it too. The detector name is not a classification of the change.

Where it shows up:
- `tools/intelligence_run.py RUN --calibration NORMAL_RUN ...` adds a section `early_warning` to the report.
- `tools/run_report.py --early-warning EW.json` shows the alarms beside the window verdicts.

Test `early_warning` (calibration on a 30 s normal run):

| Case | Result |
|---|---|
| 8 further normal runs | no alarm |
| IMU step of +300 µs (1.5σ of its jitter) at 15 s | `mean up` at 15.15 s; `max_age` = 20 ms never fires; window verdicts identical to the same run without the step |
| IMU ramp of +50 µs per second | alarm while the ramp is at 100 µs, a two-hundredth of `max_age` |

## Holdover: `tools/holdover_forecast.py`

### Guaranteed interval
1. The last 30 s of samples before the reference is lost go through F1 (`core/cg_calib.c`). F1 returns the interval of the true time of the last raw stamp. The interval holds if the declared latency bounds hold and the clock is linear within that window.

   The window was 60 s first. Research program 2 (`research/programs/p2_holdover_metrics.py`, 200 synthetic traces) found that with 60 s the thermal curvature inside the window put the truth outside the interval at holdover 0 on 4 traces, by 6.6 to 46.6 µs. With 30 s: 0 of 1000 traces. The four traces are now in the test.
2. During holdover, each later stamp is bounded by the declared drift alone. The interval grows by ±drift × elapsed time.

On these traces F1 is not applied to the whole history. A crystal whose rate follows temperature breaks the linear model over minutes, and F1 then says INVALID instead of giving a wrong interval: this happened on all 34 synthetic traces of the test.

### Experimental forecast
A one-pole RC temperature proxy from the measured load drives a quadratic model of the clock's rate error. The model predicts how the error changes; its level is anchored at the middle of F1's interval at the last sample.

The forecast is a point estimate with no bound. It never narrows the interval. If it ever falls outside, the tool reports `FORECAST_OUTSIDE_GUARANTEE`.

### Test `holdover` (34 SYNTHETIC traces, physics of `research/g3_thermal.py`)
- The truth is inside the guaranteed interval at all 10234 holdover points.
- The forecast never leaves the guaranteed interval.
- Median of the maximum error over 300 s of holdover: forecast 322 µs, linear extrapolation over the last 60 s 1000 µs.
- At 300 s the guaranteed half-width is ±30 ms, because it rests on the declared 100 ppm drift bound.

Turning the forecast into a bound needs real crystals, temperature cycles and an independent reference: research program 2 in `docs/research_programs.md`.
