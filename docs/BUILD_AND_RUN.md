# Build and run CHRONOGATE

This is the detailed operator guide. The short version is in the [README](../README.md#quick-start). The
record of the first QNX 8.0 run, with the exact QEMU command line, is in [qnx_qemu_run.md](qnx_qemu_run.md).

## 1. Host build and tests (Linux, macOS)

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

* Tests build with AddressSanitizer and UBSan by default (`-DCG_SANITIZE=OFF` to disable).
* The formal tests (`skew_bounds_smt`, `lifecycle_smt`, `arbiter_smt`), `receipt_sign` and `mcap_import` are
  skipped (exit code 77), not failed, when `z3-solver`, `cryptography` or `mcap` are missing, and `tfpg` skips
  its restoration-plan (MILP) checks without `highspy`. Install them with
  `python3 -m pip install z3-solver highspy numpy cryptography mcap`.
* `sh ci/host_ci.sh` runs the whole host matrix: Debug with ASan + UBSan (all tests), Release without
  sanitizers and clang (both without the `slow` label).
* On Windows use WSL or MSYS2 (gcc or clang) for the host tests. MSVC is not supported.

End-to-end tests run whole scenarios through `cg_host_sim` and judge them by exit code, sanitizer output and
`cg_runcheck`, never by matching stdout. The baseline must produce exactly one anomaly (the camera on an unknown
clock) and the fault scenario a fixed set. Malformed scenarios, a disk-full log and damaged run directories must
fail.

### One run by hand

```sh
./build/cg_host_sim -c config/demo.conf -o logs/host_demo -r host_demo
./build/cg_runcheck logs/host_demo --host            # seals: manifest.json, exit 0 only if COMPLETE
./build/cg_runcheck --verify logs/host_demo --host   # later: has anything changed since sealing?
python3 tools/analyze_run.py logs/host_demo --mode host
python3 tools/run_receipt.py logs/host_demo --mode host --write logs/host_demo.receipt.json
python3 tools/run_report.py logs/host_demo --mode host -o logs/host_demo.html --receipt logs/host_demo.receipt.json
python3 tools/window_card.py logs/host_demo --mode host --window 1:21
```

`cg_host_sim` uses virtual time. It validates the logic and the log format and says nothing about QNX IPC cost
or real-time behaviour.

### One command per scenario

```sh
scripts/reproduce.sh clock_offset        # normal, clock_offset, lost_candidate, all
scripts/reproduce.sh usecases            # distributed_nodes, vibration, microgrid
BUILD=build sh scripts/avionics.sh runs/avionics
```

Each run is built, sealed, given a receipt outside the run directory, documented with provenance (git
revision, tree state, compiler, time) and checked against `config/episodes/expected.json`. The last line printed
is the HTML report. See [episodes.md](episodes.md) and [usecases.md](usecases.md).

## 2. QNX SDP 8.0 build

```sh
source ~/qnx800/qnxsdp-env.sh             # Windows: run qnxsdp-env.bat in a command prompt
make -C qnx clean all tests               # x86_64 (QEMU); VARIANT=gcc_ntoaarch64le for aarch64 boards
make -C qnx/cg_arbiter clean all tests    # the arbiter resource manager, built separately
```

`cg_monitor` options for the log: `--async-log` (a writer thread), `--coalesce-log` (also coalesces small
handoffs), `--log-wait-budget DURATION` (the longest wait for that writer, default 10 s; a run that
exceeds it stops INCOMPLETE with stop reason `log_timeout`, docs/engine_logging.md).

Output: `qnx/build/<variant>/` with `cg_monitor`, `cg_replay`, `cg_runcheck`, `cg_monotime` and the 19 unit test
binaries. Optional flags: `DEMO_SHUTDOWN=1` (accept the SHUTDOWN command; isolated tests only) and
`ACCEPT_IO_CONNECT=1` (see the day-1 probe below).

Tested: QNX SDP 8.0.6 on Windows 11, `qcc -Vgcc_ntox86_64` (GCC 12.2.0), no warnings.

## 3. QNX target in QEMU

Once the target below is running, `scripts/jury_demo.sh --mode qnx --scenario <name>` does the build, the copy, the
supervised run, the copy back and every host check in one command (`--doctor --mode qnx` first; settings `QNX_SDP`,
`QNX_KEY`, `QNX_SSH`, `QNX_PORT`, `QNX_DIR`; see `--help`). The manual steps follow.


```sh
mkdir img && cd img
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --data-size=512
qemu-system-x86_64 -smp 2 -cpu max -m 1G -drive file=output/disk-qemu.vmdk,if=ide \
  -kernel output/ifs.bin -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 \
  -device virtio-net-pci,netdev=n0 -device virtio-rng-pci -nographic
```

On Windows the `runimage` helper has no networking, so start QEMU directly as above. Without hardware
acceleration QEMU uses software emulation (TCG): results are functional, timing is not representative.

Copy `qnx/build/gcc_ntox86_64/` (keeping its path), `config/` and `scripts/` to `/data/cg` on the target with LF
line endings (`scp -P 2222`; Windows OpenSSH needs `-c aes128-ctr -o MACs=hmac-sha2-256` against this image).
On the target:

```sh
cd /data/cg
sh scripts/run_unit_qnx.sh                # 19 unit tests -> /tmp/chronogate_unit/summary.txt
sh scripts/run_episodes_qnx.sh            # six supervised runs -> /tmp/chronogate_runs/
BIN=./qnx/build/gcc_ntox86_64 sh scripts/run_qnx.sh run_001 config/demo.conf
PLATFORM=qemu-x86_64 sh scripts/run_qnx_bench.sh bench_001   # normal/demo/flood x batch 1/8/16/32
```

Run as root, or grant `PROCMGR_AID_PUBLIC_CHANNEL`: `name_attach()` creates a public channel. Copy the run
directories back and check each one on the host:

```sh
for e in normal clock_offset lost_candidate distributed_nodes vibration microgrid; do
  python3 tools/run_receipt.py RUNS/$e --mode qnx --write RUNS/$e.receipt.json
  python3 tools/check_episode.py RUNS/$e --mode qnx --episode $e
  python3 tools/run_report.py RUNS/$e --mode qnx -o RUNS/$e.report.html --receipt RUNS/$e.receipt.json
done
```

On QNX the selected windows must have exactly the expected verdicts. Total counts are compared with the host
numbers but are not required to match, because real arrival times can move a window across a timeout.

## 4. The supervisor, `scripts/run_qnx.sh`

* **Phases.** STARTUP, RUN, STOP, VALIDATE and FINALIZE, each with its own limit, all inside a total budget.
* **Clock.** Monotonic seconds come from `cg_monotime`. Phase waits poll once per second, so cleanup grace and
  OS stalls are not hard real-time bounded.
* **One snapshot.** Both processes get the same configuration snapshot.
* **Stopping.** Only its own processes, by PID: TERM, then KILL, then it reports the process without waiting
  forever.
* **Validation.** `cg_runcheck` runs under a watchdog too.
* **Signals.** A second signal during cleanup does not abort the cleanup.
* **Result.** TIMEOUT, INTERRUPTED, INCOMPLETE or ERROR. COMPLETE needs `cg_replay`, `cg_monitor` and
  `cg_runcheck` all to succeed.
* **Transport.** `TRANSPORT=msg` (default) uses native message passing; `TRANSPORT=ring` starts the monitor with
  `--shm-ring` and the replay with `--transport ring`, the optional shared-memory ring
  ([shm_ring.md](shm_ring.md)). Any other value is refused with exit 2. `MONITOR_ARGS` adds further monitor
  options.

Output per run: `{events,windows,batches,ipc,scenario}.csv`, `*_summary.json`, `manifest.json`,
`run_status.txt` ([run_artifacts.md](run_artifacts.md)).

Manual use: start `cg_monitor -c CFG -o RUN_DIR -r RUN_ID &`, then `cg_replay -c CFG -o RUN_DIR -r RUN_ID`,
then `kill -TERM` the monitor and run `cg_runcheck RUN_DIR`.

## 5. `cg_replay` options

`-s FILE` replays a scenario CSV instead of simulating; `-p MS` batch period; `-b N` maximum frames per batch;
`-x SPEED` time scale (0.01..100; 0 = flood, IPC benchmark only); `--ipc-timeout-ms`, `--run-deadline-s`,
`--retries`, `--retry-sleep-us`, `--busy-deadline-ms`, `--on-busy drop|abort`, `--shutdown`, `--overwrite`,
`--fsync`, `--transport msg|ring` (ring needs `cg_monitor --shm-ring`; [shm_ring.md](shm_ring.md)).

* **Deadlines.** Every sleep, send, retry and control request is clipped to one run deadline plus a per-phase
  deadline (`core/cg_budget.c`). It never sleeps towards a send time beyond the deadline.
* **Retries.** The first request uses the IPC and run budget. The BUSY phase starts only at the first explicit
  BUSY reply. A phase limit is explicit (`cg_limit_t`: UNLIMITED, or LIMITED to N ns, where LIMITED 0 has
  already expired). `--busy-deadline-ms` takes N > 0 or `none` and refuses `0`; use `--retries 0` for no
  retries. An IPC is not started with less than min(1 ms, configured timeout) left.
* **Unknown outcomes.** A timeout or transport error ends the run as INCOMPLETE without resending, because the
  outcome is unknown. Only an explicit BUSY is retried, with the same `request_id`.
* **Clock failures.** A failed clock read or sleep makes the run ERROR. It is never logged as a zero
  measurement.

Since the first target run, `cg_replay` drives the same portable client automaton (`core/cg_client_fsm.c`) as
the host simulator, through QNX adapters.

## 6. Day-1 probe (`_IO_CONNECT`)

The server follows the SDP 8.0 `name_attach()` example: every message with `type <= _IO_MAX` gets
`MsgError(ENOSYS)`, and `cg_monitor` prints the first 16 of them:

```
cg_monitor: probe: system message type=0x0100 msglen=... -> ENOSYS
```

If `cg_replay` then fails in `name_open()` instead of connecting, the target expects an `EOK` reply to
`_IO_CONNECT`: rebuild with `make -C qnx ACCEPT_IO_CONNECT=1`.

**Observed on QNX 8.0 x86_64 in QEMU (13 December 2026):** no probe line was printed and `name_open()`
connected, so `ACCEPT_IO_CONNECT` stays 0.

## 7. Receipts and signatures

```sh
python3 tools/run_receipt.py RUN --mode host --write receipt.json    # atomic, never overwrites
python3 tools/run_receipt.py RUN --mode host --verify receipt.json
python3 tools/stream_verify.py RUN --mode host                       # bounded memory, for long runs
python3 tools/receipt_sign.py --help                                 # optional Ed25519 signatures
```

A receipt binds the exact manifest bytes, run id, schemas, client outcome and supervisor record. A host run may
have no supervisor record; a final QNX receipt requires a COMPLETE one. Receipts are unsigned by default. An
independently trusted copy is needed to detect replacement.
