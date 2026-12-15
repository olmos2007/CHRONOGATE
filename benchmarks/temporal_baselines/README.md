# Temporal baselines: B0–B3 against CHRONOGATE (CG-201, reduced)

Until now CHRONOGATE was compared only with "latest value, always PASS" (`docs/CLAIMS.md` A3, A5). That baseline is weak on purpose: it shows what happens with no timing check at all, but it says nothing about what CHRONOGATE adds over a reasonable matcher. This benchmark puts four baselines and CHRONOGATE on the same input, with the same tolerances, and judges every decision against hidden true capture times.

```sh
python3 benchmarks/temporal_baselines/bench.py corpus/v1 --sim build/cg_host_sim     # all on this machine
python3 benchmarks/temporal_baselines/bench.py corpus/v1 --emit DIR                   # recordings, to run B4 elsewhere
python3 benchmarks/temporal_baselines/bench.py corpus/v1 --runs DIR                   # B4 from runs made elsewhere
```

## Setup

**Input.** The ten trials are:
- `base`, the five trials of `corpus/v1` (clock shift, transport delay, lost candidate, restart, weak observability), applied with the corpus's own transforms;
- four bench-only trials that are not in the corpus manifest:
  - `x_honest_jitter`: RADAR stamps really off by up to 22.5 ms, inside a declared 25 ms;
  - `x_drift`: the GPS clock drifts by +8000 ppm against the clock it shares with the IMU;
  - `x_drift_member`: RADAR's own oscillator runs fast by 8000 ppm, with no new mapping;
  - `x_drift_member_slow`: the same oscillator runs slow by 8000 ppm.

Each trial has 100 reference (GPS) frames, so 1,000 windows in all. Every method sees per sample the source, generation, sequence, stamp, declared uncertainty and arrival time, never the true time.

**Methods.** None of them is tuned: all use the tolerances of `corpus/v1/base/monitor.conf` (IMU 5 ms, RADAR 30 ms, max_skew 20 ms, timeout 300 ms).

| | Method |
|---|---|
| B0 | latest available sample of each member at the reference's arrival; always PASS |
| B1 | nearest stamp within tolerance at the reference's arrival; PASS if the stamps spread ≤ max_skew, else FAIL |
| B2 | timestamp-aware buffering with a watermark and the timeout (an approximate-time matcher); no candidate → no output |
| B3 | B2 with stamps as intervals ± declared uncertainty: PASS / FAIL / UNKNOWN from the skew bounds; no loss ledger, no generations |
| B4 | CHRONOGATE: `cg_host_sim` verdict and its `WINDOW_MEMBER` selection; INDETERMINATE counts as UNKNOWN |
| B5 | CHRONOGATE with the opt-in age-consistency check ([docs/age_check.md](../../docs/age_check.md)); `age_band` per source calibrated on a held-out recording (seed 43) |

**Truth.** Truth comes from the true capture times only (`bench.py` documents the rules).
- A PASS is **unsafe** when the samples it selected are not really within their tolerances and max_skew.
- Each window has one label:
  - OK: an honest, consistent selection was delivered in time;
  - BAD_TIME: a stamp is wrong beyond its declared uncertainty;
  - MISSING: the needed sample was lost in transport.
- **False FAIL** is a FAIL on an OK window. **Coverage loss** is an UNKNOWN on an OK window. **FAIL on MISSING** means a loss was reported as a timing fault.

## Result

The B4 runs were made on QNX 8.0 (x86_64 in QEMU) with `cg_host_sim` built by `qcc`. The scores are recorded in [`docs/qnx_evidence/2026-12-15_temporal_baselines/`](../../docs/qnx_evidence/2026-12-15_temporal_baselines/), and CI re-runs the whole benchmark with the Linux build and requires identical scores (`tests/tools/test_temporal_baselines.py`).

**All 1,000 windows** (truth: OK 683, BAD_TIME 307, MISSING 10):

| Method | correct PASS | **unsafe PASS** | false FAIL | coverage loss | correct reject | FAIL on MISSING |
|---|---|---|---|---|---|---|
| B0 latest available | 0 | **1000** | 0 | 0 | 0 | 0 |
| B1 nearest stamp + tolerance | 737 | **65** | 1 | 0 | 187 | 10 |
| B2 watermark/timeout matcher | 737 | **141** | 1 | 0 | 121 | 0 |
| B3 interval-aware matcher | 708 | **141** | 0 | 30 | 111 | 10 |
| B4 CHRONOGATE | 691 | **66** | 0 | 30 | 213 | 0 |
| B5 CHRONOGATE + age check | 672 | **0** | 0 | 30 | 298 | 0 |

**Unsafe PASS per trial:**

| Trial | B0 | B1 | B2 | B3 | B4 | B5 |
|---|---|---|---|---|---|---|
| base, clock_shift, transport_delay, lost_candidate, restart, weak_observability, x_honest_jitter | 100 each | 0 | 0 | 0 | 0 | 0 |
| x_drift (GPS against its own domain) | 100 | 21 | 57 | 57 | 26 | **3** |
| x_drift_member (RADAR fast) | 100 | 44 | 44 | 44 | **0** | **0** |
| x_drift_member_slow (RADAR slow) | 100 | **0** | 40 | 40 | 40 | **0** |

## What this shows, and what it does not

- **B0 is unsafe in every window**, here as in A3/A5. The GPS arrives 40 ms after capture, so the latest IMU sample is always too new. Every claim made against latest-value stays true, but that baseline is not a fair rival.
- **Against B1–B3, CHRONOGATE is not clearly safer overall.**
  - It has 66 unsafe PASS, B1 has 65, B2 and B3 have 141 each.
  - Its unsafe PASS all come from clock drift with no new mapping. A stamp-consistency check cannot see such drift until the skew becomes visible, and no method here can.
  - CHRONOGATE caught the fast-running RADAR only because its stamps ran ahead of their arrival (`FUTURE_TIMESTAMP`). On the slow-running RADAR it was fooled exactly like B2 and B3.
  - B1 had no unsafe PASS on the slow-running RADAR only because it decides at the reference's arrival, before the wrongly-stamped frame arrives. That is impatience, not insight: B1 rejected the same windows as FAIL.
  - Without a model of the clock or of the arrival times, a stamp-consistency check cannot see such drift. The age-consistency check (B5, below) adds that model.
- **What CHRONOGATE adds here:**
  - **No FAIL on a loss:** the 10 windows whose candidate was lost are INDETERMINATE, while B1 and B3 call them timing faults.
  - **No false FAIL:** B1 and B2 had one each, on honest but jittered stamps.
  - **The most correct rejects on bad clocks:** 213, against 187 for B1 and 121 for B2.
  - **The cost:** 30 windows where the declared uncertainty is too wide to decide get UNKNOWN. B1 and B2 passed them, which happened to be right here because the true stamp errors stayed within the tolerance.
- **B3 equals B4 on every trial except loss and the fast-running drift.** The interval reasoning, which is most of CHRONOGATE's verdict logic, is reproduced by a much smaller matcher. The rest comes from the loss ledger and the arrival/causality checks.

**B5, the age-consistency check.**
- B5 was added after this benchmark showed the drift blind spot. It is opt-in, and it checks each stamp against the monitor's own arrival clock ([docs/age_check.md](../../docs/age_check.md)).
- It cuts unsafe PASS from 66 to 0, with no new false FAIL and no new coverage loss on windows that were truly fine.
- The last 3 (a member chosen by its stamp, beyond its tolerance by true time, with the skew still inside `max_skew`) are excluded by the selection step: an age below the floor proves the reference's stamp ran ahead.
- Its latency band is a declared contract, calibrated here on a held-out recording.

**Limits.** These limits are written down rather than worked around:
- one synthetic corpus, from one generator, with one configuration and one seed;
- 1,000 dependent windows from 10 recordings, so there are no confidence intervals and no statistical claim;
- no calibration/holdout split, because nothing is tuned;
- no wall-clock latency or memory comparison;
- the four `x_` trials were written for this benchmark, and the RADAR-slow trial was added after the RADAR-fast result was seen, to test whether that result held;
- no real sensor data.

The roadmap's full CG-201 (corpus v2 with splits, bootstrap confidence intervals, a risk-vs-coverage plot, an external corpus) is not done.
