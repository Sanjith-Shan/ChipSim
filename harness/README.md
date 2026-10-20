# harness/: build, boot, test and report every layer, headless

One command climbs the whole bring-up ladder of the ChipSim virtual platform, the same way
locally, on the build host and in CI:

```
python -m harness build              # run the stale scripts/build_*.sh, in dependency order
python -m harness ladder             # stage 0 -> 4, stop at the first failure
python -m harness report results/ladder
```

Python 3.12, stdlib + PyYAML (+ pytest for the tests). Run from the repo root on Ubuntu
24.04; `$CHIPSIM_WORK` (default `~/chipsim/work`) holds every build output, `results/` every
run. `make help` lists thin aliases (`make ladder`, `make crosscheck`, `make test`, `make build`).

## Commands

| Command | What it does |
|---|---|
| `build [component...] [--plan] [--force]` | Runs `scripts/build_*.sh` for `qemu systemc rtl baremetal uboot tfa linux rootfs driver` (default all) in dependency order, only if stale. `--plan` prints what is stale and why. Logs and timings: `results/build/<ts>/` |
| `run <stage>` | One stage (below); writes `results/<stage>/<ts>/summary.json` |
| `ladder [--from S] [--to S] [--skip S] [--keep-going]` | The stages in order, each gating the next |
| `inject <scenario>... \| --all \| --list \| --check` | Fault-injection and model-mutation experiments (below) |
| `report <dir or summary.json>... [--aggregate]` | Markdown for each summary, plus pass rate and mean/min/max time per stage over N ladder runs |
| `stages` | List the ladder |

Options shared by `run` and `ladder`: `--qemu BIN` (another QEMU build), `--global
chipsim-dma.fault-kind=src` (any QEMU `-global`, applied to guest stages), `--trace`
(`chipsim_dma_*` trace events to `dma-trace.log`), `--random N --seed S` (cross-check),
`-j N`, `--timeout-scale X` (slow host).

### Staleness

`build` hashes, per component: every input file (repo-relative path + content; caches
ignored), its `versions.env` lines, the command line, and the hashes of the components it
depends on (`uboot -> tfa`, `linux -> rootfs`, `linux -> driver`). The hash is compared with
`$CHIPSIM_WORK/stamps/<name>.json`; a missing output also makes it stale. Content, not mtime:
`touch` does not rebuild, a changed patch does. The scripts stay idempotent on their own; the
stamps only save starting them.

## The ladder

| Step | Stage | Passes when | Runs |
|---|---|---|---|
| 0 | `spec` | regmap generated files current, REGISTERS.md tables match the YAML, every directed vector's expectations hold on the spec model | `tools.regmap check`, `check-docs`, `vectors.compile --check` |
| 1 | `smoke` | qtest `reset-values` (ID, VERSION, CAPS, every reset value) and `single` (one transfer) pass | QEMU qtest binary, `-p` subset |
| 1b | `qtest` | the full qtest suite passes | same binary |
| 1b | `models` | SystemC CTest and RTL lint + unit tests pass | `build_systemc.sh --test`, `build_rtl.sh --test` |
| 1b | `crosscheck` | no divergence between spec-py, qemu, sc-lt, sc-at, rtl on the directed (+ random) vectors | `python -m harness.crosscheck` |
| 2 | `baremetal` | TF-A -> U-Boot -> bare-metal test prints `CHIPSIM-BAREMETAL: PASS (n tests)`, boot banners in order | `scripts/run_boot.sh baremetal` via the launcher |
| 3 | `boot` | BL1, BL2, BL31, U-Boot, `Linux version`, `CHIPSIM-BOOT-OK` in that order; the guest reads `compatible = "chipsim,dma-1.0"` from `/proc/device-tree/dma@b000000` | `scripts/run_boot.sh linux --append nokaslr` via the launcher |
| 4 | `linux` | `run_dmatest.sh` exits 0: module probes, every dmatest thread passes, no splat in dmesg | `scripts/run_dmatest.sh normal` |

A stage that does not pass stops the climb; every later stage is recorded as `not-run`,
`blocked by <stage>`. The end of a ladder run prints the table, the failing stage, its
one-line reason, the triage bundle and the log directory, e.g.

```
FAILED at stage baremetal (hang): no console output for 45 s (last boot stage: bare-metal test entry)
triage: results/ladder/20261204T.../baremetal/triage.md
logs:   results/ladder/20261204T.../baremetal
```

Why this order localizes failures: each stage adds exactly one layer on top of what the
previous one proved. `spec` proves the documents, the register map and the vectors agree
before any model is blamed. `smoke` is the register file of one model, `qtest` its behaviour,
`crosscheck` its agreement with three independent models. Only then does software run on it:
bare metal (no OS, no driver: firmware + device), then the boot chain (firmware + device tree),
then the driver under Linux. A failure at stage N with N-1 passing says which layer to look at.

## The QEMU launcher and the triage bundle

Every guest run goes through `harness.qemu.QemuRun` (`baremetal`, `boot`; `linux` too as soon
as `scripts/run_dmatest.sh` forwards `-- <qemu args>` to run_boot.sh, which the stage detects;
until then stage 4 runs the script as a plain command, without QMP triage, `--trace` or
`--global`):

- QEMU always gets a QMP socket, so a failing guest is **stopped, not killed**, and inspected.
- Two clocks: a wall-clock timeout per stage and a **no-output watchdog**. A guest that prints
  nothing for N seconds is a `hang`; one that keeps printing past the deadline is a `timeout`.
  QEMU dying is a `crash`. They are different diagnoses.
- `--trace` turns on the `chipsim_dma_*` trace events into `dma-trace.log`.
- The console is cleaned (ANSI, CR) and written live to `console.log` as `seconds | text`.

On any failure or hang, `harness.triage.collect()` writes into the stage directory:

| File | Content |
|---|---|
| `triage.md` | the report: one-line diagnosis, boot stages seen with times, every CPU's PC and LR symbolized, the DMA registers decoded, the last trace events decoded, the console tail |
| `console-tail.txt` | last 200 console lines |
| `qmp-status.json` | `query-status` |
| `registers.txt` | `info registers -a` |
| `device-regs.txt` | the DMA register window (`0x0b000000`) read through the monitor (`xp`), decoded by `tools.regmap` |
| `qtree.txt`, `mtree.txt` | the `chipsim-dma` excerpts of `info qtree` / `info mtree -f` (properties: fault-kind, latencies) |
| `trace-tail.txt` | last 200 trace events, annotated by `python -m tools.regmap decode --trace` |

Symbolization: PCs are matched against the boot chain's ELFs (`bl1/bl2/bl31.elf`,
`baremetal.elf`, `u-boot`, `vmlinux`) by their text-symbol spans from `nm -n`, at the offset each
runs at (U-Boot's relocation address is read from its own `using memory ...-B for malloc()`
line, since the malloc arena ends at `relocaddr`; Linux boots with `nokaslr`), then resolved to
`function+offset` and `file:line` with `aarch64-linux-gnu-addr2line`.

### A real triage bundle

From the first ladder run of the bare-metal stage, before it passed `-icount shift=0` (bug H6
in `docs/bugs/harness.md`). Excerpt of `results/ladder/20261204T191712Z/baremetal/triage.md`
(command: `python -m harness ladder --skip models --to boot --trace --keep-going` on the build
host; the PSTATE column was empty in that run, bug H5, since fixed):

```
# Triage: stage `baremetal` FAIL

**Diagnosis:** stopped after the failure at EL? in try_psci_off()+0x34 baremetal/power.c:50 [baremetal.elf] (cpu0); last boot stage seen: bare-metal verdict

- Reason: CHIPSIM-BAREMETAL: FAIL (6/32); first failure error_codes: completed part: byte 8 of 64 differs: 0xee, expected 0xeb
- Detected after 1.0 s of guest run time

| CPU | PSTATE | PC | LR |
|---|---|---|---|
| 0 |  | `try_psci_off()+0x34 baremetal/power.c:50 [baremetal.elf]` | `try_psci_off()+0x34 baremetal/power.c:50 [baremetal.elf]` |
| 1 |  | `wait_29()+0x4 plat_helpers.o:? [bl31.elf]` | `plat_secondary_cold_boot_setup()+0x3c [bl31.elf]` |

## DMA registers (read through the monitor, decoded)
ID = 0x43534d44 (1129532740)
CAPS = 0x08281004: NUM_CH=4 MAX_BURST=16 ADDR_BITS=40 BUS_BYTES=8
IRQ_STATUS = 0x00000000: DONE=0b0000 DESC=0b0000 ERR=0b0000
CH0.CH_STATUS = 0x00000000: BUSY=0 DONE=0 ERROR=0 ERR_CODE=0 (NONE)
...
## Last DMA trace events (decoded)
chipsim_dma_read offset 0x010 -> 0x00000008  -> IRQ_STATUS = 0x00000008: DONE=0b1000 DESC=0b0000 ERR=0b0000
chipsim_dma_write offset 0x010 <- 0x00000008  -> IRQ_STATUS <- 0x00000008: DONE=0b1000 DESC=0b0000 ERR=0b0000
chipsim_dma_read offset 0x104 -> 0x00000002  -> CH0.CH_STATUS = 0x00000002: BUSY=0 DONE=1 ERROR=0 ERR_CODE=0 (NONE)
```

The secondary CPU parked in BL31's `wait_29` loop is normal (PSCI keeps it off); CPU 0 is in
the firmware's power-off path after the verdict. `info qtree` in the same bundle shows the
device's properties (`fault-kind = ""`, `lat-rd = 2`), which rules out an injection left on.

## Fault injection and model mutations: does the ladder localize failures?

`python -m harness inject --list` shows the scenarios.

- `fault-*`: the good QEMU with its fault-injection properties on (spec section 9). The standard
  bare-metal suite must notice a bus-error storm; the fault-recovery firmware
  (`baremetal-fault.bin`, which resumes each chain from `CUR_DESC`) must survive one.
- `mut-*`: one single-line "model bug" from `harness/mutations/NN-name.patch` applied to the
  QEMU device source, built into `$CHIPSIM_WORK/out/qemu-mut/<name>/bin/qemu-system-aarch64`
  (the good build is never touched), then the ladder is climbed with that binary (the `models`
  stage is skipped: SystemC and RTL do not involve QEMU). Each patch carries a header:
  `Mutation:` (what is wrong), `Spec:` (the clause it breaks), `Expect:` (where we expect it to
  be caught; the table reports what actually happened).

How a mutant is built without touching `scripts/build_qemu.sh` or the good tree: a shadow copy
of the files that script reads (the script, `versions.env`, the register header, `qemu/`) gets
the patch; the shadow's `build_qemu.sh` runs with `CHIPSIM_WORK=$CHIPSIM_WORK/mut-qemu`, whose
`src/qemu` is a `git clone --shared` of the good checkout. All mutants share that one build
tree, so after the first full build each mutant costs one recompile of `chipsim_dma.c` and a
link. `inject --check` (in CI) verifies every patch still applies to the current source.

Baseline: before the mutants, the same ladder is climbed with the good QEMU. A stage that
already fails there (today: `qtest`, see below) is *tolerated*: it does not stop a mutant's
climb and cannot be credited with catching the mutation. The catching stage is the first one
that fails on the mutant but passed on the good build.

`inject --all` writes `results/inject/<ts>/inject.{json,md}`: scenario, first stage that caught
it, its status and reason, detection time (ladder wall time up to and including the catching
stage), and the triage pointer. `--keep-going` climbs the whole ladder for each scenario and
also lists every other stage that failed.

Last run: `python -m harness inject --all` on the build host, 2026-12-04 (results/inject/20261204T195350Z/inject.json).

| Scenario | Injected | Caught by | Detection (s) | Also failing / note |
|---|---|---|---|---|
| baseline | good build | (qtest fails on the good build too, tolerated) | - | |
| mut-01-bytes-done-abort | BYTES_DONE counts one chunk too many on ABORT | crosscheck (fail) | 5.1 | 6 divergences {'reg_value': 3, 'expect': 3} |
| mut-02-w1c-clears-all | a W1C write to IRQ_STATUS clears every bit, not just the ones written | crosscheck (fail) | 5.7 | 6 divergences {'reg_value': 3, 'wait': 1, 'irq_seq': 1, 'timing': 2, 'expect': 3} |
| mut-03-dst-err-code | a destination bus error reports ERR_CODE SRC_BUSERR (2) instead of DST_BUSERR (3) | crosscheck (fail) | 5.9 | 4 divergences {'reg_value': 2, 'expect': 2} |
| mut-04-irq-ignores-mask | the interrupt lines ignore IRQ_MASK (line = any IRQ_STATUS bit of the channel) | crosscheck (fail) | 4.9 | 9 divergences {'reg_value': 3, 'wait': 2, 'irq_seq': 3, 'timing': 4, 'expect': 4} |
| mut-05-no-4k-split-src | chunks no longer split at 4 KiB source page boundaries (data still correct, timing is not) | crosscheck (fail) | 7.5 | 2 divergences {'reg_value': 1, 'timing': 1, 'expect': 1} |
| mut-06-chain-len-off-by-one | CHAIN_LEN error after 257 descriptors instead of 256 | crosscheck (fail) | 5.2 | 2 divergences {'reg_value': 1, 'mem': 1, 'timing': 1, 'expect': 1} |
| fault-src | 10% of source reads fail (standard firmware) | baremetal (fail) | 82.3 | CHIPSIM-BAREMETAL: FAIL (21/32) |
| fault-dst | 10% of destination writes fail (standard firmware) | baremetal (fail) | 81.3 | CHIPSIM-BAREMETAL: FAIL (21/32) |
| fault-desc | 10% of descriptor fetches fail (standard firmware) | baremetal (fail) | 64.8 | CHIPSIM-BAREMETAL: FAIL (11/32) |
| fault-recovery | 5% source faults, fault-recovery firmware | passed (pass) | - |  |
| fault-linux | 2% source faults under Linux dmatest | not run (error) | 2.4 | cannot apply QEMU options (fault injection): scripts/run_dmatest.sh does not forward `-- < |

Reading it: with `qtest` failing on the good build at the time (bug H7), every mutation was first
caught by the cross-check, about 5 s into the ladder; the triage pointer of each row is the
first divergence bundle (vector, every model's output, decoded report). Earlier runs with
`--keep-going` show the same mutants also failing the bare-metal stage (mut-01: `abort/ch0`,
4/32 failed), while `boot` and `linux` still passed: the Linux driver and dmatest do not exercise
abort accounting. The fault scenarios show the inverse: the standard firmware correctly refuses
to pass under injected bus errors, and the recovery firmware passes 32/32 under 5% source
faults. `fault-linux` could not run (stage 4 cannot pass QEMU options yet, see below).

## Last full ladder run

`python -m harness ladder --keep-going --random 50 --seed 7` on the build host (4 cores, shared),
2026-12-04, `results/ladder/20261204T192152Z/summary.json`:

| Step | Stage | Status | Time (s) | Counts / reason |
|---|---|---|---|---|
| 0 | spec | pass | 0.9 | 3/3 steps, 29 vectors |
| 1 | smoke | pass | 0.3 | 2/2 tests |
| 1b | qtest | **fail** | 1.0 | `test_chain`: `'irq(&d, 0)' should be FALSE` (bug H7, open) |
| 1b | models | pass | 1.3 | CTest 66/66 (builds up to date) |
| 1b | crosscheck | pass | 31.5 | 79 vectors (29 directed + 50 random) x 5 models, 0 divergences |
| 2 | baremetal | pass | 2.7 | 32/32 |
| 3 | boot | pass | 5.2 | 8 banners in order, DT node visible |
| 4 | linux | pass | 25.5 | dmatest 3165 tests, 0 failures |

Without `--keep-going` the same ladder stops at `qtest` and prints the reason and log path.

## summary.json (schema 1)

Written by every `run`, `ladder` and inject scenario to `results/<suite>/<UTC ts>/summary.json`.

```json
{
  "schema": 1,
  "suite": "ladder",                       // or the stage name, or inject/<scenario>
  "status": "pass | fail",
  "first_failure": {"stage": "...", "status": "...", "reason": "...", "triage": "path|null"} | null,
  "started_utc": "2026-12-04T19:20:00Z",
  "duration_s": 123.4,
  "run_dir": "results/ladder/20261204T192000Z",
  "context": {"stages": [...], "qemu": "...", "qemu_args": [...], "trace": false,
              "random": 0, "seed": 1, "keep_going": false},
  "git": {"commit": "sha | null", "dirty": false, "source": "git | GITHUB_SHA | ..."},
  "versions": {"QEMU_TAG": "v11.1.4", "...": "every key of scripts/versions.env"},
  "host": {"hostname": "...", "system": "Linux", "release": "...", "machine": "x86_64",
           "cpus": 4, "mem_gib": 9.7, "loadavg": [..], "python": "3.12.3", "ci": false},
  "stages": [
    {"stage": "baremetal",
     "status": "pass | fail | hang | timeout | error | skip | not-run",
     "duration_s": 6.1,
     "reason": "one line, empty on pass",
     "counts": {"passed": 32, "failed": 0, "run": 32},
     "artifacts": {"console": "results/.../baremetal/console.log"},
     "metrics": {"boot_stages": [{"stage": "bl1", "label": "TF-A BL1 (EL3)", "t_s": 0.14,
                                  "duration_s": 0.01}, ...],
                 "first_fail_s": 2.31, "diagnosis": "hung at EL2 in ..."},
     "triage": "results/.../baremetal/triage.md | null"}
  ]
}
```

`status` semantics: `fail` = the stage ran and its check failed; `hang` = no-output watchdog;
`timeout` = wall clock; `error` = the stage could not run (missing binary or script, harness
exception); `not-run` = blocked by an earlier failure. Times are host wall seconds.
`git.commit` is null on the build host, whose tree is a snapshot without `.git`; set
`CHIPSIM_GIT_COMMIT` to record it.

## Files

| File | What |
|---|---|
| `cli.py` | argparse front end |
| `stages.py` | the eight stages and the ladder order |
| `ladder.py` | gating: stop at first failure, `--keep-going`, `--from/--to` |
| `qemu.py`, `qmp.py` | the launcher (QMP, watchdog, trace) and a stdlib QMP client |
| `console.py` | boot banner timeline, bare-metal verdict and test-line parsers |
| `triage.py` | the triage bundle and symbolization |
| `build.py` | components, input hashing, stamps |
| `inject.py`, `mutations/` | fault scenarios, mutant builds |
| `summary.py`, `result.py` | summary.json, stdout table, markdown report, aggregation |
| `crosscheck/` | the multi-model cross-check (its own README: `vectors/README.md`) |
| `tests/` | `python -m pytest harness/tests` (pure logic + launcher with a scripted fake guest) |

CI: `.github/workflows/ci.yml` runs the same commands in four jobs (fast, models, qemu, boot).
