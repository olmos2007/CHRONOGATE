# Codelab: find, prove and reproduce a timing fault across sensor streams

**Time:** about 15 minutes once the prerequisites are installed. **Level:** you can build C with CMake and run a shell script.

Two sensor streams can each look healthy while their timestamps disagree. A fusion step that pairs "the latest GPS fix" with "the latest IMU sample" then combines data that were never captured together. In this codelab you will:

1. check your machine with one command;
2. run a scenario with a hidden clock error and get a sealed, verifiable run;
3. read which windows failed and **why that failure is proven, not just suspected**;
4. tell a proven failure (FAIL) from a case where the evidence is missing (INDETERMINATE);
5. show that a changed run file is detected;
6. repeat the same run on QNX 8.0 over native message passing, if you have a QNX target.

Everything below uses `scripts/jury_demo.sh`, a thin wrapper over the project's existing tools. Every step it runs is written to a log, and it stops with a non-zero exit at the first failure.

## Prerequisites

| For | You need |
|---|---|
| Steps 1–5 (host) | Linux or macOS, `cmake` 3.16+, a C11 compiler (gcc or clang), Python 3.8+ (standard library only), git |
| Step 6 (QNX) | QNX SDP 8.0 (`qcc`), a QNX 8.0 target reachable over SSH (for example the QEMU image of [BUILD_AND_RUN.md](BUILD_AND_RUN.md#3-qnx-target-in-qemu)), `ssh` and `tar` on your machine |

```sh
git clone https://github.com/olmos2007/CHRONOGATE.git
cd CHRONOGATE
```

## Step 1: check your machine

```sh
scripts/jury_demo.sh --doctor --mode host
```

Expected: every line `ok`, then `doctor: ready for --mode host`. A `MISSING` line names the fix, for example:

```
  MISSING  cmake
           fix: install CMake 3.16+ (Linux: apt install cmake; macOS: brew install cmake)
doctor: not ready for --mode host (fix the MISSING items above)
```

## Step 2: run a scenario with a hidden clock error

The `clock_offset` scenario has an IMU (100 Hz), a radar (20 Hz) and a GPS (10 Hz) that is the reference of each fusion window. GPS frames 20–39 are stamped 25 ms late: a clock error the configuration does not know about. The window's limit is `max_skew = 20 ms`.

```sh
scripts/jury_demo.sh --mode host --scenario clock_offset
```

Expected output (timings vary):

```
jury_demo: mode host, scenario clock_offset, revision 1a2b3c4d5e6f
[1] build, run, seal, receipt, report, expected verdicts (scripts/reproduce.sh clock_offset) ... ok
[2] re-verify the run against its receipt (tools/run_receipt.py --verify) ... ok
    verdicts: PASS 80, FAIL 20, INDETERMINATE 0
jury_demo: all 2 steps passed in 25 s; log: .../runs/jury/<time>-host/clock_offset.jury.log
.../runs/jury/<time>-host/clock_offset/report.html
```

What happened in step 1: the monitor core was built, the scenario ran through it, `cg_runcheck` sealed the run directory (a manifest with the size and SHA-256 of every file), a receipt was published **outside** the run directory, and `tools/check_episode.py` compared the selected windows with the verdicts written down in `config/episodes/expected.json` before any run.

## Step 3: read the result

Open the `report.html` path printed last. It is a single file and works offline. Choose **Review exceptions**: 20 windows (1:21 to 1:40) are FAIL, the windows around them PASS.

Now ask why one window failed:

```sh
python3 tools/window_card.py runs/jury/<time>-host/clock_offset/run --mode host --window 1:21
```

From the QNX run of this scenario (step 6), the card reads:

```
Window 1:21 (session 1)  FAIL  [SKEW_EXCEEDED, evidence COMPLETE, closed READY]
  reference GPS #20 (generation 1) at 109814532031370 ns
  max_skew 20.000 ms; selected 2 of 2 members
    member         IMU #66     ... |Δref| 5.000 ms (tolerance 5.000 ms)
    member       RADAR #240    ... capture ... ± 1000 ns ... |Δref| 23.000 ms (tolerance 30.000 ms)
  skew 23.000 ms; L 22.999 ms (GPS#20 vs RADAR#240); U 23.001 ms (GPS#20 vs RADAR#240)
  decision: ... L = 22.999 ms > 20.000 ms: the limit is exceeded whatever the true capture times are.
```

Read it from the bottom:

- every timestamp has an uncertainty (the radar's clock ticks in microseconds: ± 1000 ns), so the true skew is not one number but an interval [L, U];
- **L**, the smallest skew consistent with all the uncertainties, is already above `max_skew`. That is why the verdict is FAIL and not "probably too late": no choice of true capture times inside the declared bounds makes this window acceptable;
- the card names the pair of samples that attains each bound, so you know which stream to look at (here the GPS reference against the radar).

Compare window 1:20, just before the fault (`--window 1:20`): its upper bound U is below 20 ms, so it is a PASS whatever the true times are.

## Step 4: a missing sample is not a failure

```sh
scripts/jury_demo.sh --mode host --scenario lost_candidate
```

Expected: `verdicts: PASS 80, FAIL 0, INDETERMINATE 17`. Here a 1 kHz IMU runs against a 256-slot buffer while GPS frames are held 400 ms in transport, so some IMU samples that could have belonged to a window are gone before the window can close. Open a card for window 1:31:

```sh
python3 tools/window_card.py runs/jury/<time>-host/lost_candidate/run --mode host --window 1:31
```

From the QNX run:

```
Window 1:31 (session 1)  INDETERMINATE  [INCOMPLETE, evidence PARTIAL, closed READY]
  ...
    missing        IMU  NO_MATCH_IN_WINDOW: the nearest sample was outside the tolerance; nearest #3048 at 184.000 ms > tolerance 1.000 ms
  flag LOSS: a sample the rule could have selected was lost (retention, eviction or overflow)
  flag MERGED: decided on a widened loss-ledger interval (conservative)
  decision: Incomplete: 1 of 2 members selected; missing IMU (NO_MATCH_IN_WINDOW). ...
```

The IMU sample that belonged to this window is gone, and the monitor's loss ledger says so (`LOSS`). The verdict is INDETERMINATE, not PASS and not FAIL: the evidence cannot settle the question. A latest-value pairing would have used the IMU sample from 184 ms away and given a confident answer. CHRONOGATE does not turn missing evidence into a pass.

## Step 5: a changed run is detected

The receipt binds the manifest, which binds every file. Change one verdict and verify again:

```sh
R=runs/jury/<time>-host/clock_offset
cp -r $R /tmp/tampered
sed -i '5s/PASS/FAIL/' /tmp/tampered/run/windows.csv
python3 tools/run_receipt.py /tmp/tampered/run --mode host --verify /tmp/tampered/receipt.json
```

Expected:

```
Receipt rejected: windows.csv: SHA-256 differs from the manifest
```

with exit status 2. (This detects changes made after sealing by anyone who cannot also replace the receipt. Signing the receipt is optional and described in [run_artifacts.md](run_artifacts.md).)

## Step 6: the same run on QNX 8.0

On QNX the monitor (`cg_monitor`) and the replay client (`cg_replay`) are separate processes that talk over native QNX message passing (`MsgSend`/`MsgReceive`/`MsgReply` and pulses), supervised by `scripts/run_qnx.sh` and sealed on the target by `cg_runcheck`.

```sh
export QNX_SDP=$HOME/qnx800          # the directory holding qnxsdp-env.sh
export QNX_KEY=$HOME/.ssh/id_ed25519 # the key given to mkqnximage --ssh-ident
# defaults: QNX_SSH=root@127.0.0.1 QNX_PORT=2222 QNX_DIR=/data/cg
scripts/jury_demo.sh --doctor --mode qnx
scripts/jury_demo.sh --mode qnx --scenario clock_offset
```

Recorded output on QNX 8.0 x86_64 in QEMU (software emulation, 2 vCPUs) on 2026-12-15:

```
[1] build for QNX with qcc (.../qcc, make -C qnx all VARIANT=gcc_ntox86_64) ... ok
[2] reach the QNX target (root@127.0.0.1 port 2222) ... ok
    target: QNX chronogate 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
[3] copy binaries, config/ and scripts/ to /data/cg on the target ... ok
[4] run on QNX: cg_monitor + cg_replay via MsgSend, supervised and sealed (scripts/run_qnx.sh) ... ok
[5] copy the sealed run back from the target ... ok
    status=COMPLETE
[6] write the receipt outside the run directory (tools/run_receipt.py) ... ok
[7] write the HTML report and JUnit (tools/run_report.py) ... ok
[8] check the expected verdicts (tools/check_episode.py --mode qnx) ... ok
[9] re-verify the run against its receipt (tools/run_receipt.py --verify) ... ok
    verdicts: PASS 80, FAIL 20, INDETERMINATE 0
```

The verdicts are those of the host run: they are judged on capture times, not on when the frames happened to arrive. The report's provenance section records the platform, the target's `uname`, and the SHA-256 of the binaries that ran.

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `python 3.8+ not found` on Windows | `python3` may be the Microsoft Store alias. Set `PYTHON=/path/to/python.exe` or install Python 3; the script also tries `python` and `py` |
| step "reach the QNX target" fails | the target is not running or not on that port: start QEMU (BUILD_AND_RUN.md section 3), check `QNX_SSH`, `QNX_PORT`, `QNX_KEY` |
| SSH fails with a cipher or MAC error | the default `QNX_SSH_OPTS` select `aes128-ctr` and `hmac-sha2-256` for the mkqnximage SSH server; set `QNX_SSH_OPTS=""` for another target |
| `results are never overwritten` | choose another `--out` directory; earlier results are kept as they are |
| `check_episode ... DIFFERS` for `vibration` or `distributed_nodes` under QEMU | expected under software emulation: `vibration` sends 37,810 frames in one second and every frame arrives older than its 5 ms `max_age`; `distributed_nodes` can abort one more window when an arrival moves across a timeout. The window verdicts still match; the script reports the difference and exits non-zero rather than hiding it |
| `Permission denied` from `name_attach` on the target | run as root or grant `PROCMGR_AID_PUBLIC_CHANNEL` (BUILD_AND_RUN.md) |

## What this codelab does not show

- QEMU with software emulation is not real time: no timing figure from it is a QNX real-time figure. Nothing here ran on hardware.
- The scenarios are synthetic; the faults are injected by the replay client.
- CHRONOGATE observes; it does not control anything. A FAIL is a proven timing violation of the configured bounds, not a statement about the cause.

Further reading: [episodes.md](episodes.md) (the three episodes), [usecases.md](usecases.md), [ARCHITECTURE.md](ARCHITECTURE.md), [CLAIMS.md](CLAIMS.md).
