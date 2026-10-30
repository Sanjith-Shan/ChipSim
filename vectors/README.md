# vectors/ and harness/crosscheck/

One vector set drives every model of the DMA block (docs/CONTRACT.md "Vector format").

| Piece | Command |
|---|---|
| Compiler, YAML to `.vec` + `<name>.expect.json` | `python -m vectors.compile vectors/directed/*.yaml --out build/vectors/directed --check` |
| Executable spec model runner (model `spec-py`) | `python -m vectors.specmodel_runner --vec x.vec --out x.jsonl [--param lat_rd=3]` |
| Constrained-random generator | `python -m vectors.gen --seed 1 --count 200 --out build/vectors/random [--profile single\|contended\|leftover\|mixed] [--knob abort_prob=0.5]` |
| Generate until coverage closes | `python -m vectors.gen --seed 1 --until-covered --max-count 2000 --out build/vectors/random` |
| Functional coverage | `python -m vectors.coverage build/vectors/directed build/vectors/random --json cov.json` |
| Cross-check | `python -m harness.crosscheck --models spec-py,qemu,sc-lt,sc-at,rtl --vectors vectors/directed --vectors build/vectors/random -j 8` |
| Shrink a divergence | `python -m harness.crosscheck.shrink x.vec --models spec-py,rtl` |
| Tests | `python -m pytest vectors/tests` |

## Files

- `specmodel.py`: REGISTERS.md as readable Python. Reference timing (5.1) per channel,
  event-driven over integer ns, same-instant rule (4.4), undefined in-flight bytes (4.3, 6).
- `compile.py`: the YAML schema (documented in its docstring). Symbolic registers and fields
  (`CH1.CH_CTRL: {ENABLE: 1, START: 1, BURST: 3}`), a `descriptors:` chain layout helper,
  `fill`, `read`/`check` with value or field-wise expectations, `read_mem` with
  `expect_equal_to` segments, `wait_irq` with expected time, `advance`, `soft_reset`,
  `expect_irq` edge lists, `models_exclude`. It always enforces the vector rules (ends idle,
  10 ns grid, latencies >= 1, no MR over undefined bytes); `--check` also verifies every
  expectation on the spec model.
- `directed/`: 29 vectors named by spec section, expectations derived by hand from the spec
  text (the derivation is in each file's comments), not from the model.
- `gen.py`: two profiles. `single`: one channel busy at a time, mid-flight reads/aborts/resets
  at least `margin_ns` from any observable event, timing-exact expectations. `contended`: 2-4
  channels at once on disjoint memory, only timing-independent observables asserted.
- `coverage.py`: 97 bins (error code x channel, BURST, chunk-limit kinds, chain length,
  abort phase, concurrency, W1C, mask, irq line edges, DESC irq source, ignored writes, ...).
- `regs.py`: register names from the generated `tools.regmap` module (local fallback table).
- `tests/planted_bug.py`: a copy of the spec model with an off-by-one in BYTES_DONE on abort,
  used to prove the cross-check and the shrinker.

## Timing classes

- `single` profile, class `exact`: one channel busy at a time; times exact on every model up to
  the rtl tolerance below.
- `contended` profile: several channels busy; only timing-independent observables asserted;
  AT-vs-RTL time differences go to `timing_contended_report`.
- class `leftover` (spec 5.2 "Leftover bursts"): the vector STARTs while a burst cut off by an
  ABORT or SOFT_RESET still holds the bus. Contention-modelling models (rtl, sc-at) start that
  chain later, reference-timing ones (spec-py, qemu, sc-lt) do not. `vectors/timing_class.py`
  finds these STARTs on the spec model (`SpecModel.leftover_until`) and marks the reads that
  depend on the delay (PERF_CYCLES from then on, reads while the restarted chain runs) as
  timing-dependent. Data checks stay exact on every model; times and those reads are exact
  within the reference group and report-only (`timing_leftover_report`) against rtl/sc-at.
  The compiler and generator record it in the sidecar (`timing_class`, `leftover_restarts`).
  Directed: only `s2_2_start_gating` (its ABORT+START). The generator's `single` profile never
  STARTs inside the window (it waits for the bus); the `leftover` profile (every 8th vector of
  `mixed`, or knob `leftover_restart_prob`) does it on purpose.

## Cross-check rules

Each model is compared with the first one listed and with the expectation sidecars. Exact:
R values, MR hashes, WAIT timeout and lines, per-channel irq level sequences. Times (R, WAIT,
irq): exact between spec-py/qemu/sc-lt/sc-at; **10 ns (one bus cycle) for any pair with rtl**.
Why one cycle: the RTL runner (CONTRACT.md) does ops issued while idle for free and reads in
zero time while busy, but each register write issued while a channel is busy costs one cycle,
paid back at the next ADV/WAIT. Vectors issue at most one such write per time step while the
engine is active, where active means a channel BUSY or a leftover burst draining, and the START
that activates it counts as that step's first write. `vectors/timing_class.py:active_write_runs`
implements the rule; the generator follows it in every profile, the compiler rejects
non-contended vectors that break it (unless they exclude rtl), and the shrinker keeps repros
inside it. So no record can be more than one cycle off. Measured (`tools/wsl 'python3 -m harness.crosscheck --models
spec-py,sc-lt,sc-at,rtl --vectors vectors/directed -j 3 --out results/crosscheck/v2'`): max
|dt| vs rtl = 10 ns on 500 timed records; 0 ns on 120 random vectors (seed 1). Override with
`--tol a:b=ns` or `--tol rtl=ns`. PERF_CYCLES gets the same tolerance in cycles.
Runner commands live in `harness/crosscheck/models.py`; override with `CHIPSIM_RUNNER_<NAME>`
or `--runner name='cmd'`. A sidecar can exclude models that cannot hit its exact instants
(`models_exclude: [rtl]`). Output: `summary.json` plus one triage bundle per diverging
(vector, model pair) under `divergences/` (vector, sidecar, every model's output, decoded
`report.txt`). Exit 1 on any divergence.
