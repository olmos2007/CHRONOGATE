# First QNX 8.0 run: build with SDP 8.0, run in QEMU (2026-12-13)

This is the first time CHRONOGATE was compiled with the real QNX SDP 8.0 and run on a QNX 8.0 target. The target is QNX 8.0 x86_64 in QEMU with **software emulation (TCG)**: this PC has no hardware acceleration for QEMU enabled. Every result below is a QNX result, but no timing number here is a real-time figure. Nothing has run on hardware yet.

All artefacts are in [`qnx_evidence/2026-12-13_qemu_x86_64/`](qnx_evidence/2026-12-13_qemu_x86_64/).

A second, complete pass on the same target later that day (clean rebuild, all of the below again, plus the avionics scenarios with the QNX monitor and the QNX arbiter process) and the host test matrix are in [`TEST_REPORT.md`](TEST_REPORT.md), with evidence in [`qnx_evidence/2026-12-13_full_pass/`](qnx_evidence/2026-12-13_full_pass/).

## Setup

| Item | Value |
|---|---|
| SDP | QNX Software Development Platform 8.0.6 (QNX Software Center), non-commercial licence, Windows 11 host |
| Compiler | `qcc -Vgcc_ntox86_64`, GCC 12.2.0 |
| Target image | built with the SDP's `mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G --data-size=512`, root login by a dedicated SSH key |
| Target | `QNX chronogate 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64` |
| Emulator | QEMU 11.1.0 for Windows, `-accel tcg,thread=multi -smp 2 -cpu max -m 1G`, user-mode network with SSH forwarded to the host |
| Source | the commit that adds this file; binaries built from `SOURCE_REV` in `environment.txt` |

The SDP stays on the PC it is licensed to. Only the CHRONOGATE binaries, `config/` and `scripts/` were copied to the target (scp), and only run artefacts were copied back.

## Results

The final run below was made with the committed sources (`d3d7710`, recorded in `unit/summary.txt` and `target_info.txt`) after a clean build. `final_run.log` is the target's own log of it.

| Step (docs/target_validation.md) | Result |
|---|---|
| 1. Build (T41) | `make -C qnx clean all tests`: no errors and **no warnings** (`build.log`) |
| 2. Unit tests on the target (T41) | **19 of 19 pass** (`unit/summary.txt`) |
| 3. Day-1 probe (T27) | `name_attach` works as root without extra abilities (`serving /dev/name/local/chronogate`); `name_open` from `cg_replay` connects; no `_IO_CONNECT` probe line, so `ACCEPT_IO_CONNECT` stays 0. The config-digest refusal (step 3.4) was not exercised |
| Episodes and use cases | all 6 runs COMPLETE and sealed; **5 AS EXPECTED**; `vibration` has the expected verdicts but DIFFERS in one event count (below) |
| T45a `normal.conf` | COMPLETE, `cg_runcheck --verify` VERIFIED, **exactly 1 anomaly** (`CLOCK_DOMAIN_UNKNOWN`, the camera clock) |
| T45b `demo.conf` | COMPLETE, VERIFIED, **7/7 injected faults matched** |
| T48 repeat of `demo.conf` | all 100 windows have the same status, close reason, evidence, verdict and flags as d1; the same 17 event types; one timing-dependent count differs (`AGE_EXCEEDED` 1 vs 3) |
| Avionics arbiter (`qnx/cg_arbiter`, docs/avionics.md section 4) | built with no warnings; unit test **317 of 317 checks**; the resource manager and the line process give **identical answers on 30,001 frames**, and both match the independent reference model with **0 mismatches** (below) |

### Episodes and use cases

Run with `scripts/run_episodes_qnx.sh` on the target, then sealed and checked on the host with `tools/run_receipt.py` (write, then verify: CONSISTENT), `tools/check_episode.py` and `tools/run_report.py` (`host_checks.txt`).

| Episode | Run | PASS / FAIL / INDETERMINATE (host reference) | `check_episode` |
|---|---|---|---|
| `normal` | COMPLETE | 100 / 0 / 0 (100 / 0 / 0) | AS EXPECTED |
| `clock_offset` | COMPLETE | 80 / 20 / 0 (80 / 20 / 0) | AS EXPECTED |
| `lost_candidate` | COMPLETE | 80 / 0 / 17 (80 / 0 / 17) | AS EXPECTED |
| `distributed_nodes` | COMPLETE | 119 / 0 / 41 (119 / 0 / 41) | AS EXPECTED |
| `vibration` | COMPLETE | 47 / 0 / 3 (47 / 0 / 3) | DIFFERS: `AGE_EXCEEDED` 37,809, expected 128 |
| `microgrid` | COMPLETE | 70 / 10 / 40 (70 / 10 / 40) | AS EXPECTED |

Every window count equals the host's, and every selected window has its expected verdict. Each run has a receipt (`<episode>.receipt.json`) and a self-contained HTML report (`<episode>.report.html`).

**Vibration is at the limit of what emulation can carry.** The scenario sends 37,810 frames in one second (a 25.6 kHz accelerometer and a 12.8 kHz microphone), one IPC round trip per frame. Under QEMU's software emulation a round trip takes about 0.6 ms at the median, so the client falls behind the real-time schedule:

* In the final run the client still delivered every frame before its run deadline (19 s instead of 1 s). Every frame then arrived more than its `max_age` of 5 ms after capture, and the monitor said so: 37,809 `AGE_EXCEEDED` events instead of the 128 caused by the injected late burst. The window verdicts are judged on capture times, so they are unchanged and equal the host's. `check_episode` reports DIFFERS on that one count, as it should.
* In an earlier run with the same client (`first_attempts/attempt3_vibration_*`) the emulator was slower, the client automaton stopped at its run deadline (outcome `DEADLINE`, 27,433 of 37,810 frames sent), and the run was INCOMPLETE with no verdict.

Either way CHRONOGATE never turns a run it could not keep up with into a clean PASS. A faithful vibration run needs QEMU with hardware acceleration (KVM, or WHPX on Windows) or a board.

### Catch-up batching (2026-12-14)

Since this run `cg_replay` batches adaptively. A frame is still never sent before its own send instant, but a client that is behind its schedule puts every frame already due into the next message, up to the batch limit (`cg_batcher_next_due`). Only the grouping of frames into messages changes, never their order or content, and on time the batches are exactly those of the plain schedule (unit test `scenario`, `test_batcher_catch_up`). The monitor and its lifecycle rule are unchanged. `--no-catch-up` restores the old behaviour.

The first target pass with catch-up found a problem: in `lost_candidate` (a 1 kHz IMU against a 256-slot buffer, backpressure by design) late 32-frame batches kept coming back BUSY while single frames still fitted, 6 batches were dropped after the BUSY deadline and the run was INCOMPLETE. How many frames a late batch may add is therefore a window driven by the monitor's backpressure, as in TCP congestion control (`cg_catch_up_window_t`): it doubles from 1 while batches are accepted, a BUSY reply closes it and halves its threshold, and then it grows by one per accepted batch (unit test `test_catch_up_window`).

Second pass with the window, same build otherwise (`qnx_evidence/2026-12-14_catch_up/`): 19 of 19 unit tests, all six episodes COMPLETE with the same verdicts as before (5 AS EXPECTED, vibration DIFFERS on the `AGE_EXCEEDED` count as before), n1, d1, d2, autopilot and twin COMPLETE and verified, d1/d2 7 of 7 faults matched, T48 identical, arbiter check 0 mismatches. The numbers below come from `compare_runs.py` in that directory; "before" is the full pass of 2026-12-13 (`qnx_evidence/2026-12-13_full_pass/`).

| Run | Status (elapsed) | Messages (with BUSY retries) | Frames per message | Round trip p50 / p99 | Log drain total | `AGE_EXCEEDED` | Frame age p50 / max | PASS / FAIL / INDET |
|---|---|---|---|---|---|---|---|---|
| vibration, before | COMPLETE (21 s) | 37,810 | 1.0 | 0.13 / 0.56 ms | 4.08 s | 37,809 | 3.27 / 7.93 s | 47 / 0 / 3 |
| vibration, catch-up | COMPLETE (12 s) | 1,186 | 31.9 | 2.41 / 10.70 ms | 3.02 s | 37,809 | 1.32 / 2.51 s | 47 / 0 / 3 |
| vibration, `--no-catch-up`, same pass | INCOMPLETE (63 s, run deadline) | 26,147 | 1.0 | 0.74 / 3.75 ms | 11.21 s | 26,147 | 14.73 / 30.30 s | 33 / 0 / 2 |
| lost_candidate, before | COMPLETE (14 s) | 11,071 | 1.0 | 0.29 / 0.79 ms | 1.77 s | 2,468 | 0.19 / 0.81 s | 80 / 0 / 17 |
| lost_candidate, catch-up | COMPLETE (20 s) | 4,958 | 2.3 | 0.59 / 5.09 ms | 2.51 s | 2,518 | 0.23 / 0.91 s | 80 / 0 / 17 |
| normal, before | COMPLETE (12 s) | 1,601 | 1.0 | 0.54 / 1.85 ms | 0.47 s | 0 | - | 100 / 0 / 0 |
| normal, catch-up | COMPLETE (12 s) | 1,517 | 1.1 | 0.49 / 1.67 ms | 0.40 s | 0 | - | 100 / 0 / 0 |

What this shows, and what it does not:

* **Vibration**: 32 times fewer messages, the run 9 s shorter, and frames 2.5 times younger at the median and 3 times at the maximum. The `AGE_EXCEEDED` count does not move: every frame is still older than its 5 ms `max_age` when it arrives. Per frame the monitor's core needs 7.7 us, but the monitor spends 3.0 s writing the log (37,809 `AGE_EXCEEDED` rows and the batch rows) on a 1 s scenario, and every drain delays the next `MsgReceive`. Under software emulation the bottleneck is now the monitor's log I/O, not the IPC.
* **lost_candidate**: the window kept every batch (125 BUSY replies, 0 dropped, against 377 BUSY replies before) and halved the number of messages. It did not make the run faster: under backpressure the buffer, not the transport, sets the pace.
* **Runs on time** (normal, gate, avionics) are practically unchanged: catch-up only acts when the client is late.
* **Variance.** The `--no-catch-up` run in the same pass hit its run deadline (63 s) where the same client finished in 21 s the day before: the Windows host was compiling at that time. Elapsed times here show the emulator and the host's load, not QNX.

### Hardening (2026-12-14)

A later pass with the same catch-up client (it was the `msg` half of a transport comparison) found a rare failure: `lost_candidate` dropped one 5-frame batch after its 20 BUSY retries and the run was INCOMPLETE (no verdict, never a false PASS). The cause is older than catch-up. The monitor frees buffer space on its 50 ms tick, but 20 retries with a fixed 1 ms pause wait only 20 ms plus the round trips, so whether a batch survives depended on how slow the round trips happened to be. The earlier plain runs had come within 3 attempts of the limit (18 of 21); catch-up makes the client reach a full buffer more often. Three changes, each with its own test, and no change to the monitor's lifecycle rule or to the wire protocol:

* **BUSY backoff** (`cg_busy_pause`, `cg_busy_cover`, unit tests `budget` and `client_fsm`): the pause before a retry doubles after every BUSY reply of a batch, up to the configuration's tick by default (`cg_replay --retry-sleep-max-us`, 0 = the old fixed pause). 20 retries now wait 763 ms, more than group timeout + tick (350 ms here), whatever the round trip. `cg_replay` warns when its retries cannot cover that time; with the old pause it now says so (`warn/` in the evidence). The host simulator keeps its fixed pause.
* **Log rows without `fprintf`**: the monitor's drain runs on its receive path, and formatting a row with `fprintf` parsed a format of up to 21 conversions each time. Rows are now built with a bounded appender and one `fwrite`. The bytes are those of the former formats (unit test `log` compares 30,000 extreme and random rows), and a row that does not fit is refused with `EOVERFLOW` instead of being cut.
* **Wire fuzzing** (unit test `wire_fuzz`): 100,000 seeded requests through the monitor's dispatcher (valid, mutated and random, from the session owner and from intruders, misaligned every other call), with invariants after every call, and every reply the server built, damaged on purpose, through the client's checks.

Target pass (`qnx_evidence/2026-12-14_hardening/`): 20 of 20 unit tests, among them `wire_fuzz` (100,000 requests, 40,542 batches accepted, 569,432 checks, 0 failures) and `log`; all six episodes COMPLETE with the same verdicts as before, receipts consistent; `lost_candidate` ten times, alternating with and without the backoff:

| `lost_candidate`, 5 runs each | COMPLETE | BUSY replies per run | Most attempts for one batch | Longest wait for one batch |
|---|---|---|---|---|
| backoff (default) | 5 of 5 | 95 to 119 | 9 | 271 ms |
| fixed 1 ms pause (`--retry-sleep-max-us 0`) | 5 of 5 | 130 to 145 | 10 | 106 ms |
| fixed 1 ms pause, the failing run of the transport pass | INCOMPLETE | 532 | 21 (limit) | 57 ms |

The failure is rare and did not happen in these ten runs. What changes is the margin: with the backoff a batch can wait 763 ms within its 20 retries, with the fixed pause 20 ms plus round trips; the backoff also sends a fifth fewer BUSY retries.

Log rows: in the same process on the target, a row costs 16 to 18 us with the appender and 103 to 117 us with `fprintf` (`unit/test_log.out`, information only, not a check). In the episode runs the total drain time fell to between a fifth and a half of the catch-up pass (vibration 3.02 s to 1.16 s, `lost_candidate` 2.51 s to 0.48 s, normal 0.40 s to 0.17 s, microgrid 0.35 s to 0.13 s; `log_drain_compare.md`), although the emulator was slower during this pass (vibration took 28 s instead of 12 s, and the core needed 23 us per frame instead of 8). The vibration `AGE_EXCEEDED` count still does not move under emulation.

Two counts moved with timing and are not caused by these changes: `distributed_nodes` aborted 6 windows at the node's restart instead of 5 (the restart arrived while one more window was still open; the window verdicts are the same, 119 / 0 / 41), so `check_episode` reports DIFFERS on that count; and `normal` had 81 `AGE_EXCEEDED` events in this slow pass (0 before; its expected file does not pin the count).

### Shared-memory transport (2026-12-14)

An optional transport, switched on per run with `TRANSPORT=ring scripts/run_qnx.sh ...`: batches go through
a sealed shared-memory ring with pulses instead of `MsgSend` ([shm_ring.md](shm_ring.md)). With msg and ring
runs interleaved, every run of both was COMPLETE with the same window verdicts, a client that corrupts the
ring loses it while the monitor keeps serving, and the ring was not faster (between equal and a third
slower per request). `MsgSend` stays the default. With the ring branch's build all 21 unit tests pass on
the target.

### What emulation does to timing

These numbers come from software emulation and are not QNX performance figures:

| Run | IPC round trip p50 / p99 / max | `handler_ns` p50 / p99 | Log drain max (budget 5 ms) |
|---|---|---|---|
| n1 `normal.conf` | 0.56 / 2.6 / 8.6 ms | 85 / 487 us | 5.1 ms (over budget once) |
| d1 `demo.conf` | 0.61 / 3.3 / 12.2 ms | 91 / 836 us | 6.9 ms (once) |
| d2 `demo.conf` | 0.63 / 1.9 / 4.0 ms | 94 / 479 us | 6.2 ms (once) |

Timing also varies from run to run with the load on the Windows host. An earlier `normal.conf` run (before the final build) had 56 `AGE_EXCEEDED` events, and the final one has none. The skew values of d1 and d2 differ by about 0.3 us, because every run is rebased on the target's own monotonic clock (`gate/run_diff_d1_d2.txt`).

### Avionics arbiter as a resource manager

The command arbiter of `docs/avionics.md` was built from the merged `main` (`64659d1`, in `arbiter/summary.txt`) with `make -C qnx/cg_arbiter clean all tests` (no changes to its sources were needed; the Makefile gained only the `tests` target) and checked on the same target:

* `test_arbiter` on the target: 317 checks, 0 failures (`arbiter/test_arbiter.out`).
* `target_check.sh`: the line process `cg_arbiter_host` and the resource manager `cg_arbiter_rm` at `/dev/cg_arbiter_check` (devctl STEP, frame time from the request, reset allowed for the test) answered the same 30,001 frames, 572 of them malformed on purpose. The two outputs are byte for byte identical (`host.out`, `rm.out`, one SHA-256), and on the host `test_arbiter_formal.py check` finds 0 mismatches against the independent Python reference model for each.
* The frame file and the reference answers are regenerated byte for byte by `test_arbiter_formal.py frames` (hashes in `arbiter/summary.txt`), so they are not stored.

The client reports a slowest frame of 0.98 ms through the resource manager; under emulation that is not a timing figure. The arbiter's real-time behaviour on QNX is still unmeasured.

## Defects the first target run found (fixed here)

1. **`scripts/run_qnx.sh` never started the client.** With `set -u`, the QNX 8.0 `ksh` treats an empty `"$@"` as an unset parameter (`@: parameter not set`). Fixed with `${1+"$@"}`. Evidence: `first_attempts/attempt1_episodes.log`.
2. **`cg_replay` did not use the client automaton.** V3.3 stage C moved the client decisions into the portable automaton `cg_client_fsm`, but `cg_replay` still had its own loop and never recorded the automaton outcome. Both validators therefore refused every QNX run (`client: COMPLETE with a skipped or failed operation, or another automaton outcome`), even though the monitor and the client had both finished cleanly. `cg_replay` now runs `cg_client_run` through QNX adapters (`name_open`, `MsgSend` under `TimerTimeout`, `CLOCK_MONOTONIC`), the same automaton as the host simulator. Evidence: `first_attempts/attempt2_*`.
3. **Host tools on Windows.** The SDP's Windows host tools have no `cmp`, which the build-flag stamp used (now compared with the shell), and `tools/run_receipt.py` cannot `fsync` a directory on Windows (the receipt file itself is still fsynced before it is linked into place).

## Reproduce

On the build host, with the SDP environment (`qnxsdp-env.bat` or `qnxsdp-env.sh`):

```sh
make -C qnx clean all tests
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --data-size=512   # in an empty directory
```

Start QEMU (on Windows the `runimage` helper has no networking, so start it directly):

```sh
qemu-system-x86_64 -smp 2 -cpu max -m 1G -drive file=output/disk-qemu.vmdk,if=ide \
  -kernel output/ifs.bin -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 \
  -device virtio-net-pci,netdev=n0 -device virtio-rng-pci -nographic
```

Copy `qnx/build/gcc_ntox86_64/`, `config/` and `scripts/` (with LF line endings) to `/data/cg` on the target (`scp -P 2222`; Windows OpenSSH needs `-c aes128-ctr -o MACs=hmac-sha2-256` against this image), then on the target:

```sh
cd /data/cg
sh scripts/run_unit_qnx.sh
sh scripts/run_episodes_qnx.sh
```

Copy `/tmp/chronogate_runs` back and seal and check each run on the host as `docs/episodes.md` describes.

For the arbiter: `make -C qnx/cg_arbiter clean all tests` and `sh scripts/arbiter_target_bundle.sh runs/arbiter_target` on the host; copy `qnx/build/gcc_ntox86_64/arbiter/*` and the bundle (LF line endings) to one directory on the target, put `arbiter.conf` also under `config/avionics/` there, run `./test_arbiter` and `sh target_check.sh`, then check `rm.out` and `host.out` on the host with `python3 tests/tools/test_arbiter_formal.py check runs/arbiter_target/expected.csv rm.out`.
