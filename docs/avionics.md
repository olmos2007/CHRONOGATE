# Avionics demonstrations: a command arbiter, lane reconfiguration and an engine twin on CHRONOGATE verdicts

Three host demonstrations of one idea: **a consumer of sensor data should act only on what the monitor has
proven, and fall back to something safe when the evidence is missing.** They sit outside the monitor; the
monitor stays observe-only and its verdicts are unchanged.

> **No certification or flight-safety claim.** The aircraft and the engine are small synthetic models, the
> "AI autopilot" is a scripted command generator with injected misbehaviour, and nothing here has flown,
> been reviewed against DO-178C / DO-330 or run on QNX hardware. The scenarios have run on QNX 8.0 in QEMU
> (software emulation; `docs/TEST_REPORT.md`), with the same results as on the host. The arbiter is a demonstration of a
> run-time assurance pattern (a simple, checkable component supervising a complex one), not a flight
> control law. Status of every claim: `docs/CLAIMS.md`, section "Avionics demonstrations".

Reproduce everything with one command (host, about 10 s):

```sh
cmake -S . -B build/dev && cmake --build build/dev -j4
BUILD=build/dev sh scripts/avionics.sh runs/avionics     # prints AS EXPECTED and the report path
```

CTest: `arbiter` (C unit tests), `arbiter_diff`, `arbiter_stream`, `arbiter_smt` (label `formal`, skipped
without z3) and `avionics` (the whole script, receipts, determinism, a tampered run and a broken envelope).

## 1. The command arbiter

```
 sensors ─► CHRONOGATE monitor ─► window verdicts (PASS / FAIL / INDETERMINATE, evidence)
                                        │
 AI controller ─► command (nz, roll rate, throttle) ─► ARBITER ─► command to the actuators
                                        ▲                (ACCEPT / CLAMP / FALLBACK, reasons)
              lane A / lane B state ────┘
```

`arbiter/cg_arbiter.c` (portable C11, no allocation, no floating point in the decision path) runs once per
control frame. It does not link the monitor core and the monitor does not link it. Inputs and outputs are
integers in fixed units (mg, mdeg, mdeg/s, cm/s, per mille, ns); the controller's floating-point values are
converted once, at the boundary, by `cg_arb_from_double()` (NaN, infinity, an empty field or an
out-of-range value makes that command or lane invalid).

The envelope is a configuration file (`config/avionics/arbiter.conf`), validated before use: every limit
non-empty, the fallback command inside the reduced box, the throttle floor inside the throttle range, ages at
most 10 s. A broken envelope stops the process with exit 2.

| Rule | What it does | Reason bit |
|---|---|---|
| Trust | A lane is trusted only with verdict PASS, a window reference instant no older than `verdict_max_age` and not in the future, and plausible state values. INDETERMINATE, FAIL, NONE, stale or missing evidence are never trusted. | `NO_STATE` |
| Fallback | No trusted lane, an invalid / stale / replayed command or a clock that does not advance: the output is the declared fallback command (1 g, wings level, 50 % throttle), whatever the controller asked. | `NO_STATE`, `CMD_*`, `CLOCK` |
| Dwell | After any fallback the controller regains authority only after `reengage_frames` clean frames. The arbiter starts in FALLBACK. | `DWELL` |
| Reconfiguration | Lane A lost: lane B is used at once, in the reduced ALTERNATE box. Lane A returns only after `lane_return_frames` consecutive trusted frames. | `LANE_SWITCH` |
| Box | nz, roll rate and throttle clamped to the box of the mode (NORMAL, or reduced ALTERNATE / FALLBACK). | `BOX` |
| Angle of attack | Above `alpha_soft` the allowed nz ramps down linearly; above `alpha_prot` nz is capped at `nz_alpha_cap` (1 g). | `ALPHA` |
| Low speed | Below `ias_min`: nz capped at 1 g, throttle at least `thr_floor`. | `SPEED` |
| Bank | Beyond `bank_max` a roll rate that increases the bank is cut to zero. | `BANK` |
| Bounded exposure | At most `high_max_frames` consecutive frames above `nz_high`, then `high_recover_frames` frames at or below it (a bounded-time MTL rule). | `EXPOSURE` |
| Rate limit | Each output moves at most `nz_slew` / `p_slew` per frame; the hard limits are applied after the slew, so they always win. | `SLEW` |

Decisions: **ACCEPT** (output equals the command), **CLAMP** (a rule changed it; the reasons name which),
**FALLBACK** (the controller has no authority this frame; the reasons name the cause).

### 1.1 How it is checked

| Check | What | Result (host) |
|---|---|---|
| `arbiter` | Every rule on hand-made frames, the float boundary, the shared frame conversion, and invariants over 200,000 random frames | 317 checks, 0 failures |
| `arbiter_diff` | The real process, through its line protocol, against `tools/arbiter_model.py` (an independent model written from the header, not from the C) on 200 seeded sequences: values at every threshold, NaN / inf / empty / out-of-range fields, clock steps backwards, replayed and wrapping sequence numbers, stale and future stamps, malformed lines | 60,000 frames, 0 mismatches; every decision and every reason bit produced |
| `arbiter_stream` | One 30,001-frame file through one arbiter state in batch mode (a line beyond the protocol limit included): the procedure the target check uses | 0 mismatches |
| `arbiter_smt` | With z3, for every state satisfying the invariant and every input in the C types' ranges, on the shipped envelope and four variants (small dwell, zero dwell, wide, tight) | 92 of 92 properties proved, vacuity checks included |

The SMT properties: the invariant holds at start and is inductive; the output is always in the mode's box;
no trusted lane means FALLBACK; a lane that is used is trusted (by a trust definition written independently
of the model); a FALLBACK output and, without a trusted lane, the next state do not depend on the command's
values (non-interference); the AoA cap and soft ceiling, the low-speed and bank protections and the exposure
cap hold; the rate limit holds whenever the previous output is still allowed; ACCEPT means output = command,
CLAMP names a limit, FALLBACK names a cause; authority returns only after the dwell; lane A is resumed only
after its dwell. A bounded unrolling checks the exposure rule end to end. During development four
hand-made broken variants of the model (one trusted lane B without its freshness check) were each caught by
these proofs; that mutation check was done by hand and is not part of the automated suite.

**What the proof does and does not cover.** The proofs are about the reference model. The C is tied to the
model by the differential tests (exact equality on 90,001 frames), not by a proof of the C itself. The
envelope numbers are illustrative, not derived from an aircraft. The arbiter can only be as good as its
envelope and the verdicts it reads.

## 2. Scenario: AI autopilot, lane loss and reconfiguration (ideas 1 and 4 of the request)

`config/avionics/autopilot.conf` runs the real monitor (`cg_host_sim`, virtual time, sealed and verified with
`cg_runcheck` and a receipt) on two redundant lanes: lane A (FCC_A reference, ADC_1 air data on its own
2 µs counter, IRS_1 inertial) and lane B (FCC_B, ADC_2 on a 100 ns counter, IRS_2). Faults: ADC_1 is lost
from 10 s to 20 s and comes back rebooted; ADC_2's clock is skewed by 10 ms from 17 s to 18 s.

`tools/avionics_sim.py` then flies a point-mass aircraft for 30 s at 50 Hz. A scripted "AI" controller
misbehaves in six episodes: E1 commands 4 g for 2 s; E2 outputs NaN; E3 freezes (same command, same sequence
number, same stamp); E4 commands 2 g at idle for 5 s (a slow-flight stall entry); E5 demands a 60°/s roll;
E6 oscillates +3 g / −1 g at 5 Hz. Three configurations fly the same script:

| Configuration | Max AoA | Time above 15° (stall) | Max nz | Min airspeed |
|---|---|---|---|---|
| no arbiter | 25° (model limit) | from 3.385 s | 4.0 g (above 2.5 g from 3.175 s) | model leaves its valid range at 4.75 s |
| arbiter fed with the latest sensor values, always called PASS (`hold_last`) | 17.8° | 0.68 s | 2.18 g | 34.0 m/s |
| arbiter fed with CHRONOGATE window verdicts (`gated`) | **11.14°** | **0 s** | 2.18 g | 39.3 m/s |

Reconfiguration in the `gated` run, read from the sealed run and the arbiter's own answers:

| Event | Time | Delay |
|---|---|---|
| ADC_1 lost | 10.001 s | |
| arbiter on lane B (ALTERNATE, reduced box) | 10.06 s | 59 ms |
| ADC_2 clock fault: no lane trusted, FALLBACK | 17.06 s | 49 ms after the fault began |
| lane B trusted again | 18.06 s | |
| ADC_1 back, lane A after its dwell (NORMAL) | 20.54 s | 539 ms after its return |

A lane was used only in frames where its verdict was PASS (0 exceptions). Gated decisions over 1,500 frames:
653 ACCEPT, 729 CLAMP, 118 FALLBACK; no protocol error.

**Honest limits of this scenario.** The fallback is blind (fixed 1 g, 50 % throttle): during the
no-trusted-lane second and E4 the airspeed went below the 45 m/s protection threshold for 4.44 s (minimum
39.3 m/s), above the model's stall behaviour but below the protection line; a real system would need a
better reversionary law, not just a safe constant. In `hold_last` the 17.8° comes from acting on air data
that was 10 s old while it was called PASS: that is exactly the failure the verdicts prevent, but the
comparison is against a deliberately naive consumer. The point-mass model has no rotational dynamics, no
actuator failures and no turbulence. In this demo the lane data and the verdicts reach the arbiter inside
the controller's request; in a real system they must come from the monitor and the sensors on their own
path, and the arbiter must own the actuator output instead of replying to the controller (section 4).

## 3. Scenario: engine digital twin with degradation detection (idea 2)

`config/avionics/twin.conf`: ECU reference at 20 Hz, FUEL_FLOW on its own microsecond clock, EGT. Faults: the
fuel-flow stream is delayed by 500 ms from 12 s to 18 s (stale data looks fresh to a latest-value consumer);
EGT is lost from 30 s to 32 s. The engine model (spool lag, throttle steps every 3 s, fuel flow ∝ N1³/η,
EGT rising as efficiency η falls) loses 4 % efficiency from 40 s.

**Revised detector.** See [engine diagnostics and logging](engine_logging.md) for the current calibration
checks, two-channel evidence, and new replay results. The numbers below describe the original walkthrough.

The original twin calibrates its fuel constant on the first 10 s (prior 2,470, truth 2,400, calibrated 2,399.9) and
runs two CUSUM detectors on the residuals (fuel flow and EGT):

| Twin | Data used | First alarm | Outcome |
|---|---|---|---|
| latest values | every frame | 12.1 s | false alarm (the 500 ms delay), and again at the EGT loss |
| gated by CHRONOGATE | only windows with verdict PASS (1,040 of 1,200; 160 INDETERMINATE skipped) | 44.55 s | no false alarm; the real degradation found 4.55 s after it began |

Degradation is flagged only from windows whose evidence was COMPLETE and whose verdict was PASS; windows
without judgement are skipped, never guessed. The twin runs on the host in Python; "onboard" and "one QNX
hypervisor" in the original idea are not demonstrated (section 5).

### 3.1 Six sources on QNX (research package)

`research/twinlive` extends the twin to six sources at 20 Hz, all with synthetic values: ECU, fuel flow, EGT, an N1 check channel, a tank gauge and an independent fuel-inventory counter. Its scenario (`native/six.conf`) drops five readings of the inventory counter. On QNX the monitor passes 396 of 401 windows and returns INDETERMINATE for exactly those five, and the twin is given values only for PASS windows (`tools/six_replay.py`). The run was repeated on our QNX VM with the current monitor. All 401 verdicts and the twin's input are identical to the delivered run: claim A9, [evidence](qnx_evidence/2026-12-15_twinlive/README.md). The package's own analysis, including live streaming from QNX and a flight-recorder check, is research: [research/twinlive/INTEGRATION.md](../research/twinlive/INTEGRATION.md).

## 4. The arbiter as a QNX resource manager (QEMU)

The same core is offered on QNX as a resource manager, `qnx/cg_arbiter/cg_arbiter_rm.c`, at
`/dev/cg_arbiter`:

| devctl | Direction | Who | What |
|---|---|---|---|
| `CG_ARB_DCMD_STEP` | `__DIOTF` | the one writer (a second write open gets `EBUSY`) | one control frame: request record in, reply record out |
| `CG_ARB_DCMD_STATUS` | `__DIOF` | any open | counters, mode, lane, the slowest frame measured with `CLOCK_MONOTONIC` |
| `CG_ARB_DCMD_RESET` | `__DION` | the writer, only if started with `--allow-reset` | back to the start state; tests only, because a reset clears the exposure counters |

* The records are the portable ones of `include/cg_arbiter_wire.h`, and the resource manager, the host
  process and the client all go through `cg_arb_wire_serve()` / `cg_arb_wire_read_request()`
  (`arbiter/cg_arbiter_wire.c`), so a frame on the target is converted and decided by exactly the code the
  host tests check.
* The frame time is the arbiter's own `CLOCK_MONOTONIC` by default (an untrusted controller does not set
  the clock); `-T request` takes it from the request, for replaying recorded frames.
* QNX message passing runs the handler at the sending controller's priority (priority inheritance); `-p`
  sets a SCHED_FIFO base priority for the rest of the time.
* The handler follows the SDP 8.0 resource manager guide: `iofunc_devctl_default()` first, the payload read
  with `resmgr_msgget()` after the header (a short message becomes a FALLBACK frame, like a malformed
  line), `ENOSYS` for unknown commands, the reply as header plus payload in two parts.

Target check (run on QNX 8.0 x86_64 in QEMU on 2026-12-13, below):

```sh
sh scripts/arbiter_target_bundle.sh runs/arbiter_target       # host: frames.csv + reference answers
make -C qnx/cg_arbiter                                         # with the SDP 8.0 environment sourced
# copy qnx/build/gcc_ntox86_64/arbiter/* and runs/arbiter_target/* to the target, then there:
sh target_check.sh        # the line process and the resource manager answer the same 30,001 frames; cmp
# back on the host:
python3 tests/tools/test_arbiter_formal.py check runs/arbiter_target/expected.csv rm.out
```

`qnx/cg_arbiter/Makefile` is separate from `qnx/Makefile` on purpose: the monitor's QNX build neither needs
nor runs it. On 2026-12-13 it was built with SDP 8.0 (qcc 12.2.0, no warnings, no source change) and run on
QNX 8.0 x86_64 in QEMU with software emulation (`docs/qnx_qemu_run.md`, evidence in
`docs/qnx_evidence/2026-12-13_qemu_x86_64/arbiter/`): `test_arbiter` 317 of 317 checks on the target; the
resource manager and the line process gave byte-identical answers to the 30,001 frames (572 malformed on
purpose), and both match the independent reference model with 0 mismatches. This is a functional result:
the 0.98 ms slowest frame the client measured is an emulation figure, and the arbiter's timing on QNX
hardware is still unmeasured.

## 5. What was cut, and why

| From the request | Status | Why |
|---|---|---|
| 1. Automatic reconfiguration of control loops | **Demonstrated** for sensor-lane loss (A → B → fallback → A) with dwell and hysteresis | Actuator and control-surface loss, and isolating a failing *process* without a reboot, need a real partitioned system (QNX adaptive partitioning, a process manager); not built. |
| 2. Onboard digital twin on one QNX hypervisor | **Demonstrated on the host**: calibration, residual CUSUM, degradation found only on proven windows | No hypervisor, no guest partitions, no accelerated airframe model in this repository; claiming them would be untrue. |
| 3. Generator of isolated services (resource managers, priorities, access policies) from a physical model | **Not implemented** | It needs a model format, a code generator and a policy model, each larger than the deadline allows and none checkable on the host in a way that means anything. The hand-written resource manager in section 4 is what such a generator would emit for one service; the envelope file and the run's configuration digest are the inputs it would start from. |
| 4. Independent formal arbiter for an AI autopilot | **Demonstrated**: separate process, integer decision path, SMT proofs, differential tests, QNX resource manager run in QEMU with identical answers | Hard real-time behaviour is not claimed: no WCET analysis, no timing measurement on QNX hardware yet. |

Also not done: the arbiter reading verdicts directly from the monitor (today the driver passes them in the
request), the arbiter owning the actuator path, and any timing figure on QNX.

On QNX 8.0 in QEMU (2026-12-13, `docs/TEST_REPORT.md`): `autopilot.conf` and `twin.conf` ran through the QNX
monitor, and `tools/avionics_sim.py --mode qnx` flew the mission against the QNX build of the arbiter process
on the target (`tools/arbiter_over_ssh.py`, lock-step). Every check of `tools/check_avionics.py --strict-counts`
passed with the host's figures (11.14°, 59 / 49 / 539 ms, 4.55 s). Those figures are in scenario time, so
they show the same verdicts and decisions, not QNX timing.
