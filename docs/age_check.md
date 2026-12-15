# Age consistency: when a stamp's clock and its arrival disagree (opt-in)

The temporal-baselines benchmark (`benchmarks/temporal_baselines/`) showed CHRONOGATE's main blind spot. A clock that drifts without a new mapping produces stamps that look consistent, and CHRONOGATE passed 66 windows whose samples were not really consistent (claim A7). It only caught a clock that ran *fast*, because those stamps ended up in the future (`FUTURE_TIMESTAMP`). It missed the same clock running *slow*.

The monitor has a second clock it trusts: its own arrival time. `age = arrival - capture` is the transport latency minus the stamp's error. When a stamp clock drifts, the age moves with it. This check uses that, inside the interval model the verdict already uses.

## Configuration

Per source, off unless `age_band` is set. Every existing configuration is unchanged, and so is its config digest.

```ini
[source 2]
age_band = 2500us     # the spread of this source's transport latency (calibrate it, see below)
age_learn = 20        # frames that learn the age floor (default 20)
```

## Rule

1. **Learn.** The first `age_learn` frames of each session that have a valid mapping learn the **floor**, the smallest age seen. During learning nothing changes. After learning the floor is frozen; a smaller age later is not learned (otherwise a fast drift would carry the floor with it).
2. **Widen.** Every later frame's stamp uncertainty grows by `|age - floor| + age_band`. The future-stamp check before it still uses the declared uncertainty only.
3. **Same rules as before.**
   - If the widened uncertainty exceeds `max_mapping_uncertainty`, the frame is handled like a mapping whose declared uncertainty is over the limit. The sample is not aligned on, and `CLOCK_MAPPING_UNCERTAIN` is logged once per transition.
   - Otherwise the widened interval goes into the window's skew bounds. A window passes only if even the widened intervals fit `max_skew`.
4. **Select.** Member selection keeps choosing the sample nearest the reference by stamp, within the member's tolerance. Then the sign of `a = age - floor` is used:
   - An age below the floor means the stamp moved ahead. With the latency between the floor and floor + `age_band`, the true time lies in `[t + a - age_band - u, t + a + u]`, `u` being the uncertainty before widening.
   - A positive `a` may be a slower transport, so it is not used on the low side: the interval is `[t - age_band - u, t + a + u]`.
   - If the reference's interval and the selected member's interval are farther apart than the member's tolerance, the member is proven outside it. It is not selected: the window is INCOMPLETE (INDETERMINATE), and `NO_MATCH_IN_WINDOW` carries the proven distance in `uncertainty_ns` (its `value` is still the distance by stamp).

The ACCEPT and WINDOW_MEMBER events carry the widened uncertainty, so every number of a decision can still be read back from the run (`cg_runcheck` and `analyze_run.py` re-check the bounds from them).

## Why it is sound, and what it assumes

Write `L` for a frame's true latency and `e` for its stamp error.
- Assume `L` stays within `age_band` of its minimum for every frame. Assume the stamps were right, within their declared uncertainty, while the floor was learned.
- Then a frame's stamp has moved by at most `|age - floor| + age_band` since learning.
- That bound holds whatever moved it: a drifting clock (`e` changes) and a slower transport (`L` changes) look the same from the age. The check does not pretend to tell them apart.
- So the true capture time lies inside the widened interval, and a PASS still means every admissible interpretation fits `max_skew`.

Widening cannot create a PASS: it only raises the upper skew bound, or removes a sample. It can turn a FAIL into INDETERMINATE when the age says the stamp itself may be wrong. In `clock_shift`, for example, the GPS stamps jump 25 ms while their arrival times do not.

It assumes, and does not check:
- **The clock is right while learning.** A source that starts with a broken clock teaches a broken floor.
- **The latency band holds.** A transport that is slower than the band without any clock fault costs coverage (INDETERMINATE), never a false PASS. A transport that is *faster* than its learned minimum by more than the band breaks the bound.
- **Selection uses the sign of the age only where it is safe.** A positive deviation is never read as a clock running slow, so a slower transport cannot exclude a member.

## Result

The benchmark has 1,000 windows with hidden true times; B4 runs the default configuration and B5 runs with the check on. All runs were made on QNX 8.0 in QEMU, and CI reproduces the same scores with the Linux build. Evidence: [`qnx_evidence/2026-12-15_age_check/`](qnx_evidence/2026-12-15_age_check/).

**Calibration.** `age_band` for B5 is the age spread of a separate run with seed 43, × 1.25, rounded up to 0.5 ms: IMU 0.5 ms, RADAR 2.5 ms, GPS 5 ms. Every trial derives from the seed 42 recording. The rule and the values were fixed before any trial ran with the check (`calibration.txt`).

| Method | correct PASS | **unsafe PASS** | false FAIL | coverage loss | correct reject | FAIL on a loss |
|---|---|---|---|---|---|---|
| B1 nearest stamp + tolerance | 737 | **65** | 1 | 0 | 187 | 10 |
| B4 CHRONOGATE (default) | 691 | **66** | 0 | 30 | 213 | 0 |
| **B5 CHRONOGATE + age check** | 672 | **0** | 0 | 30 | 298 | 0 |

- **Unsafe PASS fall from 66 to 0**, with no new false FAIL and no new coverage loss on windows that were truly fine (30, as before).
  - Clock drift is now caught in both directions: the RADAR drifting fast (0 unsafe, as before) and slow (40 → 0), and the GPS drifting (26 → 0).
- **19 fewer correct PASS** (691 → 672), all in the RADAR-slow trial. These windows had a broken clock but, by luck, a consistent selection. B5 rejects them, which the truth counts as correct.
- **The last 3 unsafe PASS were removed by the selection step (rule 4).** They were GPS windows 27–29 of `x_drift`.
  - The GPS stamp had drifted 5.6–7.2 ms. The true skew of the selection was 10 ms, inside `max_skew` 20 ms, so the skew contract held.
  - The IMU sample chosen by stamp lay 10 ms from the reference by true time, beyond its 5 ms tolerance. The GPS age had fallen 4.4–6.4 ms below its floor, which proves the stamp ran ahead.
  - Rule 4 excludes exactly these 3 windows: they are now INDETERMINATE. No correct PASS is lost on any trial, including the 8 ms transport delay and the honest jitter, because a positive age deviation is never used against a member.
  - Before rule 4 the same runs gave 3 unsafe PASS and 295 correct rejects ([`qnx_evidence/2026-12-15_age_check/`](qnx_evidence/2026-12-15_age_check/)). With it: [`qnx_evidence/2026-12-15_age_selection/`](qnx_evidence/2026-12-15_age_selection/).
- **Off means off.** With the default configuration the new code gives byte-identical `windows.csv` and `events.csv` on all 10 trials (20 of 20 files, compared with the earlier QNX runs).
- **Tests.** The unit test `test_core` covers: learning; in-band widening; a jump below the floor; the mapping limit with one event per transition; recovery; a source without the check; re-learning in a new session. `test_alignment` (`test_age_selection`) covers rule 4: a reference stamp 8 ms ahead excludes the IMU sample (proven distance 9 ms), a reference only delayed 8 ms in transport does not, and the same stream without `age_band` passes every window.
  - With rule 4, QNX unit suite: **22 of 22** (`qnx_evidence/2026-12-15_age_selection/unit_qnx.txt`).
  - QNX unit suite, first run: 21 of 22. `test_async_log`, a module this change does not touch, exited 1 with no output captured; it passed when re-run alone.
  - QNX unit suite, second run: 22 of 22.
  - The build has no warnings.

## Limits

- One synthetic corpus, 1,000 dependent windows, no confidence intervals. The four drift and jitter trials were written for this benchmark.
- The latency band is a declared contract. On a real system it must be measured on the real transport, and queueing spikes larger than the band cost coverage.
- Drift during learning, or a transport getting faster, is not covered.
- Selection still chooses by stamp; the age can only exclude the chosen sample, never pick another one.
- Not a clock model: it does not estimate the drift rate, and nothing is corrected. The monitor still only observes.
- Related, separate and experimental: `tools/early_warning.py` (`docs/early_warning_holdover.md`) runs CUSUM detectors on the same age outside the monitor and never changes a verdict. This check is deterministic, in the monitor, and opt-in.
