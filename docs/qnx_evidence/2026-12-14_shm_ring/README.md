# Shared-memory ring transport on the target, 2026-12-14

QNX 8.0 x86_64 in QEMU 11.1 (software emulation, TCG), the same laptop and image as the earlier passes.
Built with QNX SDP 8.0 (qcc 12.2.0, no warnings) from commit `e83666e`; the branch was later rebased
without any change to the code (`git diff e83666e <this commit> -- core include qnx scripts config tests
CMakeLists.txt` is empty). The target clock in the logs is behind the real time.

| Path | What |
|---|---|
| `ring_run.log` | second pass: `test_ring 200000`, then flood, n1 and vibration in three rounds with `msg` and `ring` interleaved, d1 and `lost_candidate` once each, and the three negative runs |
| `compare.md` | `compare_runs.py` over every run of that pass (the table of `docs/shm_ring.md`) |
| `msg/`, `ring/` | those runs: summaries, `windows.csv`, `ipc.csv` (every request) and `cg_runcheck --verify` output; `events.csv` left out |
| `neg/` | ring client against a monitor without `--shm-ring`; msg client against a monitor with it; a test build of the client that corrupts the ring after 9 batches |
| `ring3/` | one frame per request (vibration, `--no-catch-up`), msg and ring interleaved in two rounds; summaries only |
| `first_pass_run.log` | the first pass, not interleaved. Its `msg lost_candidate` run is the dropped batch that led to the BUSY backoff (`../2026-12-14_hardening/`); its ring vibration runs ran while the emulator was slower and are not used for the comparison |
