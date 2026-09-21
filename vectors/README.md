# vectors/ and harness/crosscheck/

One vector set drives every model of the DMA block (docs/CONTRACT.md "Vector format").

| Piece | Command |
|---|---|
| Compiler, YAML to `.vec` + `<name>.expect.json` | `python -m vectors.compile vectors/directed/*.yaml --out build/vectors/directed --check` |
| Executable spec model runner (model `spec-py`) | `python -m vectors.specmodel_runner --vec x.vec --out x.jsonl [--param lat_rd=3]` |
| Constrained-random generator | `python -m vectors.gen --seed 1 --count 200 --out build/vectors/random [--profile single\|contended\|mixed] [--knob abort_prob=0.5]` |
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
- `coverage.py`: 96 bins (error code x channel, BURST, chunk-limit kinds, chain length,
  abort phase, concurrency, W1C, mask, irq line edges, DESC irq source, ignored writes, ...).
- `regs.py`: register names from the generated `tools.regmap` module (local fallback table).
- `tests/planted_bug.py`: a copy of the spec model with an off-by-one in BYTES_DONE on abort,
  used to prove the cross-check and the shrinker.

## Cross-check rules

Each model is compared with the first one listed and with the expectation sidecars. Exact:
R values, MR hashes, WAIT timeout and lines, per-channel irq level sequences. Times (R, WAIT,
irq): exact between spec-py/qemu/sc-lt/sc-at, 50 ns (5 cycles) for any pair with rtl, override
with `--tol a:b=ns` or `--tol rtl=ns`. PERF_CYCLES gets the same tolerance in cycles.
Contended vectors: no time compared, timing-dependent reads skipped, AT-vs-RTL time
differences reported in `timing_contended_report`. Runner commands live in
`harness/crosscheck/models.py`; override with `CHIPSIM_RUNNER_<NAME>` or `--runner name='cmd'`.
Output: `summary.json` plus one triage bundle per diverging (vector, model pair) under
`divergences/` (vector, sidecar, every model's output, decoded `report.txt`). Exit 1 on any
divergence.
