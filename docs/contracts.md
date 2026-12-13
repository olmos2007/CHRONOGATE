# Temporal contracts (V3.3 stage D2)

`tools/cg_contracts.py RUN --mode host|qnx CONTRACTS [--stream] [--quota N] [--json OUT]` checks a
sealed run against declared temporal contracts and answers PASS, FAIL or UNKNOWN for each (with
`--stream` and a quota, also RESOURCE_LIMIT). The run is read through the strict validator
(`analyze_run.load_run`); a run that does not verify is refused, and the report carries the run's
receipt digest. Exit: 0 all PASS, 1 any FAIL, 3 otherwise (UNKNOWN or RESOURCE_LIMIT), 2 error.

Example: `config/contracts/demo.contracts`.

## Language (bounded MTL)

| form | meaning at instant t |
|---|---|
| `always[a, b] f` / `eventually[a, b] f` | f at every / some instant of [t+a, t+b]; `b = inf` to the end of the run; default `[0, inf]` |
| `f -> g`, `f or g`, `f and g`, `not f` | Kleene three-valued logic |
| `kofn(k, f1, ..., fn)` | at least k operands hold (T if k are T, F if fewer than k can be T, else U) |
| `event(TYPE[, SOURCE])` | an event of that type (and source) at t |
| `fresh(SOURCE) <= D` | the newest accepted sample's mapped capture time is at least t − D |
| `gap(SOURCE) <= D` | the source's last accepted arrival is at least t − D |
| `closed(G)`, `pass(G)`, `complete(G)` | a window of group G closes at t / none closes at t with a verdict other than PASS / evidence other than COMPLETE |

Top-level only: `response(p, q, D)` = `always (p -> eventually[0, D] q)` (bounded response);
`completeness(G) >= R` (share of COMPLETE windows; PASS if COMPLETE/total ≥ R, FAIL if
(COMPLETE + UNKNOWN)/total < R, otherwise UNKNOWN).

## Semantics

Time is the monitor's arrival time in integer nanoseconds over [T0, T1), first to last observation.
Every signal is a step function, so evaluation is exact. The verdict is the formula's value at T0;
for a top-level `always`, the report also gives the first instant inside its range where the
obligation failed (`first_fail_ns`) or could not be decided (`first_unknown_ns`).

UNKNOWN only means missing knowledge:

* a window verdict INDETERMINATE (or evidence UNKNOWN in a legacy run);
* a sample from an unmapped clock (`map_valid = 0`): `fresh()` is U until the next mapped sample;
* a bounded operator whose range reaches past T1 (the run stopped, the future is unknown). An
  unbounded operator ranges over the finished run only (closed world).

Contracts are about what the monitor accepted: a sample lost upstream or refused is a real gap.

## Three evaluators

* **offline**: whole-signal interval algebra; memory proportional to the run.
* **stream** (`--stream`): transducers fed in arrival order. A verdict is emitted as soon as it is
  final (`decided_at_ns`) and never revised. A bounded operator buffers only the input segments
  inside its window; an unbounded one keeps O(1) state (a T decides everything before it; otherwise
  only the last U is kept). `peak_buffered` reports the largest number of held segments; above
  `--quota` the contract ends RESOURCE_LIMIT, never PASS or FAIL.
* **brute force** (tests only): the definition, evaluated at every nanosecond of small traces.

`tests/tools/test_contracts.py` (CTest `contracts`): 3000 random traces × formulas, offline equals
brute force at every instant and online equals offline; on every prefix of every trace the three
evaluators agree under the open-world rule, and a verdict decided on a prefix is the final one;
the quota case; demo and normal runs (offline equals online on every contract, expected verdicts).
Off-by-one mutations of either the offline algebra or the online transducer are caught.
