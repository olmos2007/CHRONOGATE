# CG-104 on QNX: a blocked log writer can no longer hang the monitor (2026-12-15)

QNX 8.0 x86_64 in QEMU 11.1 (software emulation, TCG, 2 vCPUs, 1 GiB), SDP 8.0.6, `qcc -Vgcc_ntox86_64`.
Source `90ac00b` (branch `claude/cg-104-log-budget`). The guest clock in `date_utc` is behind real time.

| File | What |
|---|---|
| `build.log` | `make -C qnx clean all tests` from `90ac00b`: 0 errors, 0 warnings |
| `unit/` | `scripts/run_unit_qnx.sh`: **22 of 22** pass; `test_async_log.out` includes the new cases (a writer blocked on a pipe; a stop while it stays blocked) |
| `before_main_6b3b0a2.log` | `tests/qnx/log_hang.sh` with the monitor of `main` before this change (`BIN=old BUDGET_ARGS=`): the monitor **never ended**; killed after the 60 s limit, no `server_summary.json` |
| `target.log`, `after.server_summary.json` | the same test from `90ac00b` with `--log-wait-budget 500ms`: the monitor ended after 7 s, exit 1, **INCOMPLETE**, stop reason **`log_timeout`**, `log_close_ok` false |
| `async_regression.txt` | `vibration` and `normal` through `scripts/run_qnx.sh` with `MONITOR_ARGS=--async-log` and `--coalesce-log` and the default 10 s budget: all **COMPLETE**, stop reason `signal`; the longest single drain was 178 ms (coalesced vibration). Run from the working tree that was committed unchanged as `90ac00b` |
| `jury_console.txt` | the six scenarios with `scripts/jury_demo.sh --mode qnx --no-build` on the `90ac00b` binaries (default synchronous log): `normal`, `clock_offset`, `lost_candidate`, `distributed_nodes`, `microgrid` AS EXPECTED; `vibration` 47/0/3 with `AGE_EXCEEDED` 37,810, the known emulator limit |

How the hang is made: `events.csv` of the run is a FIFO; its only reader (`cat`) is stopped with SIGSTOP
after the monitor starts serving, so the writer thread blocks in `write(2)` once the FIFO is full. Only the
processes started by the test are signalled, by PID.

What this does not show: the synchronous default (no `--async-log`) writes in the receive thread and is
not bounded by this change; the budget is a parameter, not a measured deadline for any workload; QEMU
timing is not real-time timing.
