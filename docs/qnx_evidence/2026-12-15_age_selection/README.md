# Age check, member selection, on QNX, 2026-12-15

QNX 8.0 x86_64 in QEMU (TCG), SDP 8.0. Code: commit `6d06385a` on branch `claude/age-rule-ui`. The rule is rule 4
of [docs/age_check.md](../../age_check.md). If an age falls below the floor, the stamp provably ran ahead. A member
that the age interval proves outside its tolerance is then not selected.

| Path | What |
|---|---|
| `build.log` | `make -C qnx clean all tests` (qcc, gcc_ntox86_64, `-Wall -Wextra -Wshadow`): no warnings, no errors. Local paths are replaced by `<checkout>` and `<sdp>` |
| `unit_qnx.txt` | `scripts/run_unit_qnx.sh` on the target: **22 of 22**, `test_alignment` with the new `test_age_selection` |
| `unit_qnx_incremental.txt` | the same suite after an incremental build with the Makefile fix below: 22 of 22 |
| `runs_b5/<trial>/` | `cg_host_sim` (built with qcc from `6d06385a`) on the ten benchmark recordings with `b5.conf` (corpus config plus `age_band`). `cg_runcheck --host` accepted all ten |
| `bench.txt`, `bench.json` | `bench.py corpus/v1 --runs ../2026-12-15_temporal_baselines/runs --runs-b5 runs_b5`: B0 to B5 |

| B5 | correct PASS | unsafe PASS | false FAIL | coverage loss | correct reject | FAIL on a loss |
|---|---|---|---|---|---|---|
| before rule 4 (`../2026-12-15_age_check`) | 672 | 3 | 0 | 30 | 295 | 0 |
| **with rule 4** | 672 | **0** | 0 | 30 | 298 | 0 |

Only the three `x_drift` windows 27–29 change. Each goes from an unsafe PASS to INDETERMINATE.

**Default configuration unchanged.** The same ten recordings were run with the corpus config (check off) by the
same binary. Their `windows.csv` and `events.csv` are byte-identical to `../2026-12-15_temporal_baselines/runs`
(20 of 20 files).

**A build note, and its fix.** An incremental `make -C qnx all tests` after the change to `cg_sample_t` produced
a `test_dispatch` that failed one check: one object had not been rebuilt against the new header. The cause is
that `qcc` writes none of the `-MMD` dependency files the Makefile relied on, so no object knew its headers.
- `qnx/Makefile` now makes every object and program depend on every header.
- After touching `include/cg_alignment.h`, an incremental build recompiles all 49 objects and programs, with no
  warnings.
- Those binaries pass the unit suite on QNX, 22 of 22 (`unit_qnx_incremental.txt`, built from `69084a7f` plus
  this Makefile change).
- The same build passed `scripts/jury_demo.sh --mode qnx --scenario clock_offset`: all 8 steps, PASS 80 and
  FAIL 20 as expected, and the receipt re-verified.
- The evidence runs above came from a clean build.

The rule was chosen offline before this run. Four candidate rules were compared on the earlier B5 runs, and all
four removed the 3. The three that read a positive age deviation as a stamp movement also cost 19–20 correct
PASS in `transport_delay` (the IMU delayed 8 ms in transport). The rule used here costs none.
