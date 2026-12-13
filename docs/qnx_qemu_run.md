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
