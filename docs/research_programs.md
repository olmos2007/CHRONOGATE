# Research programs 1–3

The review proposes three long research programs. Each needs real hardware or real recordings that the repository does not have. For each, this document separates the part that can be tested honestly now (a host scaffold on **synthetic** data, with a test) from the part that is **PROPOSED** (not started; needs equipment or recordings). None of the scaffolds is part of the monitor or changes a verdict.

CTest `research_programs` runs all three scaffolds in a short form. Full outputs: `research/results/program*.json`.

## 1. Where did the delay happen: capture → consumer

**Question.** Did the sensor stamp late, did the message travel long, or did the consumer wait for the CPU?

**Scaffold** (`research/programs/p1_latency_split.py`, corpus v1, `cg_host_sim` in virtual time). The monitor closes a window while it processes one arriving frame: the frame whose arrival equals `closed_arrival_ns` is the critical one. For each window, matched to the base run by its reference event, the method compares the decision latency (`closed_arrival − ref_ns`). If it grew, the answer is the source of the closing frame, provided that frame's own delivery time (its age) also grew. Other links whose delivery grew without deciding the time are reported as masked. A timer close, or frames of several sources at the closing arrival, gives UNDETERMINED. The injection log (the corpus transforms) is the truth.

| Trial (delay injected) | Windows decided later | Answer | Score |
|---|---|---|---|
| GPS reference +20 ms, frames 20..39 | 20 | GPS | 20 correct |
| RADAR member +20 ms, frames 40..79 | 20 | RADAR | 20 correct |
| both at once | 20 | RADAR, GPS masked | 20 correct |
| IMU +8 ms, frames 200..399 (off the critical path) | 0 | — | no decision delayed |
| GPS +17 ms (near a tie with RADAR) | 1 | GPS | 1 correct |

All verdicts stay PASS in every trial. The numbers say only that the attribution rule is consistent with the monitor's closing rule in exact virtual time. On a real target, batching, clock mapping between links and missing trace records widen the answer into an interval; the scaffold has no such uncertainty, so the review's "interval width" metric is not measured here.

**PROPOSED.**
- The consumer waiting for the CPU: link frame, IPC request, thread and window through the QNX kernel trace (`tracelogger`, kernel event classes) on the target; first application and kernel on one machine, then an external sensor.
- The sensor stamping late: needs program 3.
- Acceptance as the review states it: a known delay injected into each link in turn and into two links at once on the target, a table of correct and wrong localisations, the share of undetermined answers and the interval width.

## 2. Online calibration of different clocks with a checked error

**Question.** How long after the reference is lost can measurements still be aligned?

**Scaffold** (`research/programs/p2_holdover_metrics.py`; F1 `core/cg_calib.c` through its trace driver; synthetic thermal crystals from `research/g3_thermal.py`). The review asks for two metrics together, because coverage alone rewards uselessly wide intervals:
- **coverage**: the true time lies inside the declared interval;
- **usefulness**: the half-width is at most 10 ms, half of max_skew 20 ms of the demonstration group.

The usable holdover is the longest holdover for which both hold.

| F1 window before the loss | Traces | Coverage at 0 s | Coverage 10–300 s | Usable holdover (min / median / max) |
|---|---|---|---|---|
| 60 s (the first default of `tools/holdover_forecast.py`) | 200 (1 refused by F1 as INVALID) | 98.0 % | 100 % | 0 / 99 / 99 s |
| 30 s (the default now) | 1000 | 100 % | 100 % | 93 / 98 / 99 s |

**A defect found and fixed.** With a 60 s window the thermal curvature of the crystal inside the window put the truth outside the interval at holdover 0 on 4 traces (seeds 5025, 5039, 5056, 5141), by 6.6 to 46.6 µs. On seed 5025 the clock deviates from a straight line by up to 35 µs over those 60 s, while the interval's half-width is 53 µs. F1 is sound only if the clock is linear within the window, and 60 s was too long for this crystal model. The default is now 30 s: 0 misses in 1000 traces. The four seeds are in the `holdover` test. Usefulness ends at about 99 s because the declared drift bound of 100 ppm widens the interval by 0.1 ms per second.

**PROPOSED.**
- Connect the calibration module to the monitor's main path. Today F1 runs offline through its driver.
- Handle device restart, loss of synchronisation and recovery. The corpus `restart` trial shows the monitor abstains after a clock reset without a new mapping; restoring trust is this program's job.
- State the assumptions explicitly: a one-way delivery delay can look like a clock offset, so an external reference is needed.
- Acceptance: a hardware reference pulse (PPS), induced drift and a disconnected reference on a real target, with both metrics above.

## 3. Detecting a wrong stamp from the physical signal

**Question.** How do we notice that a driver consistently stamps later than capture while messages still arrive regularly?

**Scaffold** (`research/programs/p3_motion_offset.py`, synthetic signals only: no camera, no image processing). A true rotation rate drives both a gyro (200 Hz, with noise) and a camera "image motion" signal (30 Hz) that is shifted by a hidden stamp offset, scaled and biased (a spatial-calibration error), with noise. The estimator correlates the two over a ±60 ms grid, takes a block-bootstrap 95 % interval, and abstains (UNDETERMINED) when the motion carries too little change or the interval is wider than 10 ms.

40 episodes per profile, hidden offsets uniform in ±30 ms, a quarter of them 0 (seed 7):

| Motion | Decided | Undetermined | Median / max error | Truth in interval | False alarms (truth 0, \|estimate\| > 5 ms) |
|---|---|---|---|---|---|
| rich | 40 | 0 | 0.09 / 0.42 ms | 100 % | 0 of 10 |
| weak (5 % amplitude) | 1 | 39 | 3.00 / 3.00 ms | 100 % | 0 of 1 |
| constant rate | 0 | 40 | — | — | — |
| still | 0 | 40 | — | — | — |

A first version let the gyro's own sensor noise appear in the camera signal. Noise was then "visible" to both sensors, and one still episode out of 40 was decided. The model now gives the camera only the true motion. That artifact is exactly the kind a real recording would not have, which is one reason these numbers do not carry over to hardware.

**PROPOSED.**
- A hardware-synchronised camera/IMU recording, optical flow instead of a generated signal, and shifts hidden from the algorithm.
- Different motions plus a motionless segment. This is the motion form of the corpus "weak observability" trial; corpus v1 covers only its timestamp form.
- Acceptance: error of the estimated shift, false alarms, and the share of correctly declared "cannot be determined".
