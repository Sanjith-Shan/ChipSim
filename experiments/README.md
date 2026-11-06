# experiments/: the measurements behind RESULTS.md

One script per experiment. Each has a `--quick` mode, writes one JSON with the exact command,
the host (CPU, OS, load average) and every raw measurement, and is run from the repo root.

| Script | Experiment | Where it runs |
|---|---|---|
| `exp1_agreement.py` | model agreement: directed + seeded random vectors on all models, coverage, divergences, timing agreement per pair, and the cross-check's logged history | build host (5 models); Mac for spec-py/sc-lt/sc-at/rtl only |
| `exp2_speed_accuracy.py` | speed (sim-ns and transfers per wall-second) vs completion-time error against rtl; sc-lt quantum and DMI sweep; mid-flight observables vs quantum | build host (all speed numbers) |
| `exp3_architecture.py` | sc-at sweep channels x burst x latency at fixed payload; every point replayed on rtl | either (simulated time only, no wall-clock numbers) |
| `exp4_ladder.py` | N consecutive `harness ladder` runs, `harness report --aggregate`, `harness inject --all` | build host |
| `exp5_software.py` | dmatest volume (normal and debug kernels, fault injection, abort test), boot timeline over N boots | build host |
| `plot.py` | charts into `docs/img/` from the JSONs | Mac (matplotlib) |
| `tables.py` | prints every RESULTS.md table from the JSONs (`python3 -m experiments.tables exp2 experiments/data/exp2_speed_accuracy.json`) | anywhere |
| `common.py` | runners, host info, statistics, JSON writer | |

Output directory: `$CHIPSIM_EXP_OUT` if set, else `$CHIPSIM_WORK/results/experiments` on macOS
and `results/experiments` on the build host (`tools/wsl --pull results/experiments/<file>` to copy
back). The JSONs that RESULTS.md quotes are copied into `experiments/data/`; the bulky per-run
outputs (vectors, jsonl, logs) stay under `results/`.

Typical use from the Mac:

```
tools/wsl 'nice -n 10 python3 -m experiments.exp2_speed_accuracy --repeats 11'
tools/wsl --pull results/experiments/exp2_speed_accuracy.json
python3 -m experiments.plot exp2 results/experiments/exp2_speed_accuracy.json
```

Rule for numbers: wall-clock figures in one table come from one host, named in its caption.
Simulated-time figures (experiment 3, timing errors) do not depend on the host.
