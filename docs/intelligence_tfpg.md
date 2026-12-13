# Intelligence: failure propagation, diagnosis and restoration (V3.3 stage E)

`tools/intelligence_run.py RUN --mode host|qnx --policy POLICY --out DIR` adds a `tfpg` section to
the report (`tools/cg_tfpg.py`). Example policy: `config/intelligence_demo.json`.

## One k-of-n rule (S32-05)

`tools/cg_logic.py` holds the only k-of-n function, three-valued (Kleene): T when k operands are T,
F when even every U counted as T leaves fewer than k, otherwise U. It drives the structural what-if
(G), the failure propagation gates (P: a node needing m of n inputs fails once n − m + 1 failed),
the consumer `quorum` (HELD / LOST / UNKNOWN over what the inputs show) and `kofn(...)` in the
temporal contract language. The test `tfpg` checks that G and P give the same failed set for every
set of up to three failed roots on random graphs.

## Model

| node | meaning | gate |
|---|---|---|
| `source:N` | a sensor stream; also a basic event | all of its common causes |
| `cause:clockD` | a clock domain shared by two or more sources (automatic) | basic event |
| `cause:NAME` | declared common cause (`common_causes: {NAME: {affects: [...], delay: [lo, hi]}}`) | basic event |
| `group:N` | an alignment group | reference and every member |
| `consumer:NAME` | declared consumer, never measured | `min_available` of `requires` |

Every edge has a propagation delay [lo, hi] (`propagation.default`, `propagation.edges["a->b"]`).

## Diagnosis

One hypothesis per root, failing at an unknown onset. Observations: a source or group the run shows
DEGRADED is ALARM at its first anomaly (source) or first FAIL / INCOMPLETE / pressure window close
(group); NO_REPORTED_VIOLATION is CLEAN; anything else UNKNOWN. With detection latency L
(`detection`):

* **CONTRADICTED** — no onset and delays exist such that every alarmed node of the cone alarms within
  [activation, activation + L] while every CLEAN node of the cone would only show after the run;
* **CONSISTENT** — such a solution exists and every monitored node of the cone did alarm;
* **UNKNOWN** — a solution exists but part of the cone is unobserved or beyond the run.

An interval relaxation decides first (sound for CONTRADICTED); an SMT model (z3, one integer per edge
delay) decides exactly. `single_root_candidates` lists roots that explain every alarm; an empty list
means several independent faults or an unmodelled cause. None of this is a causal proof.

## Structure

Per consumer: minimal cut sets of roots up to order 3, dominators (nodes on every path), and the
algebraic connectivity λ₂ of the undirected graph (0 when it is disconnected; structural only).

## Restoration

For the alarmed roots, `restoration` (`repair`, `default_repair`, `budget`, `weights`) chooses the
repairs that maximise the weighted available consumers within the time budget: an exact MILP (HiGHS)
whose claimed value is checked by recomputing availability with the k-of-n rule, compared with
exhaustive search (up to 16 failed roots) and a greedy heuristic (`greedy_gap`), sequenced and
replayed by a discrete-event simulation (`simulation.timeline`). Without HiGHS the exhaustive search
is used; beyond 16 roots the status is SOLVER_UNAVAILABLE.

## Tests (`tfpg`)

400 random graphs: G == P; SMT == brute force over every onset and integer delay (both outcomes
well represented); the relaxation never contradicts a satisfiable hypothesis and is exact when no
two observed nodes share a delay; cut sets failing, minimal and complete; on pure-redundancy graphs
single-root cut sets equal root dominators; λ₂ = 0 / 1 on two fixed graphs; 200 restoration
instances: MILP == exhaustive, check PASS, simulation ends at the plan value, greedy never better
and beaten on some (the 2-of-3 vote case: MILP value 5, greedy 1); the demo run end to end.
