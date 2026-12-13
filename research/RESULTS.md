# Stage G: research experiments and their verdicts

The plan allows research methods only if they beat simple baselines. Each experiment below has a written criterion, fixed seeds, separate calibration/training and test data, and a significance test. The numbers come from `research/results/g_results.json` (full run, 292 s). Reproduce with `python3 research/g_run.py build-rel/cg_host_sim`; CTest `research_g` runs a reduced smoke version.

None of these methods is part of the monitor or of its verdicts. "Kept" means only that the method passed its criterion and is a candidate for later integration.

| Experiment | Method vs baseline | Result | Verdict |
|---|---|---|---|
| G1 change detection | CUSUM / EWMA vs static threshold and moving average, all at 5 % false alarms | Mean CUSUM and variance CUSUM win under spiky noise; under Gaussian noise the moving average is as good for steps | **Kept:** mean CUSUM + variance CUSUM |
| G2 TDA | H1 persistence (SW1PerS) vs Fisher g periodogram | Fisher g wins or ties in all 8 settings | Not kept |
| G3 RC thermal | One-pole RC + quadratic crystal model vs linear extrapolation of the rate | Median max holdover error 132 µs vs 394 µs; better in 174 of 200 cases | **Kept** as an estimator (simulation only) |
| G4 router / MoE | Nested-test expert router and mixture of experts vs logistic regression | Accuracy 0.83 (router), 0.997 (MoE), 0.995 (logistic) | Not kept: the plain classifier is enough |
| G5 diffusion | Small DDPM vs i.i.d., AR(1) and block bootstrap | Lowest MMD² (0.0036 vs 0.0065), but not significant against block bootstrap and misses the 95th percentile | Not kept: block bootstrap is the practical generator |

## G1. Change detection on the monitor's age signal (`g1_change.py`)

Every trace (100 Hz, 30 s) is replayed through `cg_host_sim`. The detectors read the monitor's own `age_ns`, which equals the injected latency exactly (3000 of 3000 frames, 0 ns difference).

The changes are small on purpose: a step of 0.5σ or 1σ (σ = 200 µs), a ramp of 50 µs/s, and jitter ×1.5 or ×2. They stay far below `max_age` = 20 ms, so the monitor's hard rule detects **none** of them. That is the gap a statistical early warning would fill.

Thresholds are set on 400 change-free traces for 5 % false alarms. The held-out false-alarm rates are 4–6.5 %. Each change has 200 test traces. Every detector is compared with the better of the two tuned baselines, using an exact McNemar test on detection and a sign test on delay, both at p < 0.01.

Detection rate / median delay:

| Noise, change | Best baseline | Mean CUSUM | Variance CUSUM | EWMA |
|---|---|---|---|---|
| Gaussian, step 0.5σ | MA 0.99 / 0.61 s | 0.99 / 0.66 s | 0.47 | 0.98 / 0.81 s |
| Gaussian, step 1σ | MA 0.98 / 0.29 s | **0.98 / 0.25 s** | 0.96 | 0.98 / 0.21 s |
| Gaussian, ramp 50 µs/s | static 0.98 / 7.4 s | **0.98 / 2.1 s** | 0.96 / 3.7 s | **0.98 / 2.3 s** |
| Gaussian, jitter ×1.5 | static 0.94 / 1.9 s | 0.70 | **0.97 / 0.43 s** | 0.79 |
| Gaussian, jitter ×2 | static 0.95 / 0.23 s | 0.96 | **0.96 / 0.13 s** | 0.97 |
| Spiky, step 0.5σ | MA 0.69 / 5.3 s | **0.97 / 1.3 s** | 0.07 | 0.16 |
| Spiky, step 1σ | MA 0.95 / 0.46 s | 0.94 / 0.51 s | 0.47 | 0.62 |
| Spiky, ramp 50 µs/s | MA 0.98 / 3.6 s | **0.98 / 2.5 s** | 0.99 / 8.9 s | 0.99 / 6.0 s |
| Spiky, jitter ×1.5 | MA 0.08 | 0.17 | **0.65 / 11.3 s** | 0.03 |
| Spiky, jitter ×2 | MA 0.28 | 0.48 | **0.98 / 5.7 s** | 0.03 |

Bold marks a significant win over the best baseline. The "spiky" noise model adds rare scheduler spikes (1 % of frames, mean 1 ms).

**Conclusion:**
- Keep the pair "mean CUSUM + variance CUSUM". It is the only combination that is never clearly worse than the baselines and wins clearly under spiky noise.
- EWMA wins only under Gaussian noise and collapses under spikes, so it is not kept.

**Next step, not done:** an early-warning section in the Intelligence report. It needs thresholds calibrated per source from change-free runs, as done here.

## G2. Topological data analysis (`g2_tda.py`)

The task is to detect a small periodic interference with an unknown period (8–40 frames) in 256-frame windows.

| Setting | AUC TDA | AUC Fisher g |
|---|---|---|
| sine 0.5σ, Gaussian | 0.54 | 0.96 |
| sine 1σ, Gaussian | 0.79 | 1.00 |
| sine 0.5σ, spiky | 0.56 | 0.85 |
| sine 1σ, spiky | 0.77 | 0.99 |
| pulse 0.5σ, Gaussian | 0.58 | 0.58 |
| pulse 1σ, Gaussian | 0.65 | 0.76 |
| pulse 0.5σ, spiky | 0.53 | 0.54 |
| pulse 1σ, spiky | 0.74 | 0.70 (difference not significant) |

**Conclusion:** not kept. The classical periodogram statistic is better or equal, and it is cheaper by orders of magnitude (0.07 s per window for TDA).

## G3. RC thermal model for clock holdover (`g3_thermal.py`)

A crystal's frequency error depends on temperature, roughly quadratically, and temperature follows the load. The simulated truth is **two**-pole and the model is **one**-pole, so the model is deliberately wrong.

After 900 s of calibration and 300 s of holdover, the maximum offset error over 200 cases is:

| Method | Median | 95th percentile |
|---|---|---|
| Last 60 s rate (best baseline) | 394 µs | 1574 µs |
| Last 300 s rate | 406 µs | 1624 µs |
| RC model | **132 µs** | **477 µs** |

The RC model is better in 174 of 200 cases (sign test p = 4·10⁻²⁸).

**Conclusion:** kept as an **estimator**, with limits:
- It does not replace F1's guaranteed interval. It is a prediction, not a bound.
- The physics is simulated. Real crystal and load data are needed before any use.

## G4. Expert router and mixture of experts (`g4_router.py`)

The task is to classify a detected degradation as a step, a ramp or a jitter increase. There are 600 training traces and 600 test traces, with mixed noise.

| Method | Accuracy |
|---|---|
| Logistic regression (baseline) | 0.995 |
| Mixture of experts | 0.997 (1 better, 0 worse; p = 1) |
| Deterministic router: nested tests | 0.83 |
| Deterministic router: first version, argmax of three statistics | 0.71 (misreads ramps as steps) |

The router's nested-test version was written after the first version failed; its threshold was fixed in advance and it was evaluated on fresh seeds.

**Conclusion:**
- Neither the router nor the MoE is kept.
- A plain logistic regression on six robust features already separates the kinds.

## G5. Diffusion generator for test traces (`g5_diffusion.py`)

The task is to generate realistic bursty latency segments (32 frames) for stress tests.

| Generator | MMD² | Error of the 95th percentile | Lag-1 error | Nearest-neighbour distance (relative) |
|---|---|---|---|---|
| i.i.d. Gaussian | 0.0229 | 0.50 | 0.34 | 1.56 |
| AR(1) | 0.0220 | 0.49 | 0.12 | 1.52 |
| Block bootstrap | 0.0065 | **0.20** | **0.06** | 1.10 |
| Diffusion (DDPM, numpy) | **0.0036** | 1.15 | 0.07 | 1.05 (does not memorise) |

**Conclusion:** not kept.
- The diffusion model has the lowest MMD², but the advantage over block bootstrap is not significant at 99 %.
- It distorts the upper tail, which is the part a stress test cares about.
- Block bootstrap is simpler and better where it matters.
