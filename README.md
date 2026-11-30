# ChipSim

ChipSim is a virtual ARM platform for pre-silicon bring-up of one hardware block: a 4-channel,
descriptor-based memory-to-memory DMA engine. The block is specified in prose and YAML, modelled
five ways, cross-checked from one vector set, and driven by real software (TF-A, U-Boot, a
bare-metal test, Linux with a `dmaengine` driver) on QEMU `virt`. Nothing here runs on silicon,
an FPGA or a commercial virtual-platform product. Every number in this repo compares models with
each other and with the spec, never with real hardware.

## Why

Software for a new chip (firmware, boot code, drivers) normally has to be ready when silicon
arrives, so teams start it on a model of the chip months earlier ("shift-left"). That only works
if the model is trustworthy, which means several models of different speed and accuracy that
are checked against one spec and against each other. ChipSim is a small, complete version of
that workflow for a single block: spec, register codegen, fast and timed models, RTL,
cross-check, firmware, boot chain, driver and the harness that ties them together. Background:
R. Leupers et al., "Virtual Platforms: Breaking New Grounds", DATE 2012, pp. 685-690
([PDF](https://past.date-conference.com/date15/files/proceedings/2012/pdffiles/07.2_1.pdf)).

## The whole thing

```mermaid
flowchart LR
  subgraph SPEC["Spec"]
    R["docs/REGISTERS.md<br/>(prose, timing, changelog)"]
    Y["spec/chipsim_dma.yaml"]
  end
  Y -->|tools/regmap| H["include/chipsim_dma_regs.h<br/>chipsim_dma_pkg.sv<br/>Python regs module"]
  R -. check-docs .- Y

  subgraph MODELS["Five models, one vector set (vectors/)"]
    P["spec-py<br/>vectors/specmodel.py"]
    Q["QEMU device<br/>qemu/"]
    LT["SystemC LT<br/>systemc/"]
    AT["SystemC AT<br/>systemc/"]
    RTL["RTL (Verilator)<br/>rtl/"]
  end
  H --> Q & LT & AT & RTL
  V["directed + random vectors"] --> P & Q & LT & AT & RTL
  P & Q & LT & AT & RTL --> X["harness.crosscheck<br/>exact data, toleranced time"]

  subgraph SW["Software on QEMU virt (Cortex-A57 x2, GICv3)"]
    BL["TF-A BL1 -> BL2 -> BL31"] --> UB["U-Boot (EL2)"]
    UB --> BM["bare-metal test (EL2)"]
    UB --> LX["Linux 6.18 + chipsim-dma.ko<br/>+ dmatest"]
  end
  Q --> SW
  H --> BM & LX

  subgraph LAD["python -m harness ladder"]
    direction TB
    L0["0 spec"] --> L1["1 smoke"] --> L1b["1b qtest / models / crosscheck"] --> L2["2 baremetal"] --> L3["3 boot"] --> L4["4 linux"]
  end
```

## The bring-up ladder

`python -m harness ladder` climbs these stages in order and stops at the first failure
(`harness/stages.py`). Each stage adds one layer on top of what the previous one proved, so the
first failing stage says where to look.

| Stage | What it proves | What it runs |
|---|---|---|
| 0 `spec` | Generated headers are current, REGISTERS.md tables match the YAML, every directed vector's hand-derived expectations hold on the spec model | `tools.regmap check`, `check-docs`, `vectors.compile --check` |
| 1 `smoke` | The QEMU device exists, reset values are right, one transfer works | qtest `reset-values` and `single` |
| 1b `qtest` | The QEMU device's full register-level behaviour at exact virtual instants | full qtest suite |
| 1b `models` | SystemC LT/AT and RTL pass their own tests, RTL lint is clean | `build_systemc.sh --test`, `build_rtl.sh --test` |
| 1b `crosscheck` | spec-py, QEMU, SystemC LT, SystemC AT and RTL agree on every vector | `python -m harness.crosscheck` |
| 2 `baremetal` | Firmware with no OS can identify, program, interrupt, abort and reset the block through TF-A and U-Boot | `scripts/run_boot.sh baremetal` (32 tests) |
| 3 `boot` | TF-A -> U-Boot -> Linux boots in order and the DMA node reaches Linux through the device tree | `scripts/run_boot.sh linux` |
| 4 `linux` | The `dmaengine` driver probes and the kernel's own `dmatest` passes with no KASAN/DMA-API/lockdep splat | `scripts/run_dmatest.sh normal` |

## What each model is trusted for

| Model | Speed class | Timing fidelity | Use it for | Do not use it for |
|---|---|---|---|---|
| spec-py (`vectors/specmodel.py`) | Python, per-event | Spec 5.1 reference timing per channel, no contention | The executable spec: deriving and checking vector expectations, shrinking repros | Anything with several channels contending for the bus |
| QEMU (`qemu/hw/dma/chipsim_dma.c`) | Fast functional; work done only when software looks | Exact 5.1 timing per channel, no contention | Running real firmware and Linux; qtest; fault injection | Performance under contention |
| SystemC LT (`systemc/src/dma_lt.cpp`) | Fast TLM: `b_transport`, DMI, temporal decoupling | Exact at the default 10 ns quantum; progress registers run ahead with a large quantum | Architecture sweeps where only end-to-end times matter | Mid-flight progress with a large quantum; contention |
| SystemC AT (`systemc/src/dma_at.cpp`) | Slower TLM: 4-phase `nb_transport`, PEQs | Burst-level bus occupancy and round-robin arbitration | Contention, leftover-burst effects, throughput of several channels | Beat-level or cycle-level questions |
| RTL (`rtl/src/*.sv`, Verilator) | Slowest; cycle-accurate | Cycle-exact; the timing reference under contention | Final say on timing; AXI protocol; SVA assertions | Booting software |

None of them models caches, DRAM behaviour, other bus masters or power.

## Quick start

Everything builds and runs on **Ubuntu 24.04 x86-64**. Third-party versions are pinned in
`scripts/versions.env` (QEMU v11.1.4, SystemC 3.0.3, TF-A v2.16.0, U-Boot v2026.10, Linux
v6.18.66, Buildroot 2026.02.3). Build output goes to `$CHIPSIM_WORK` (default `~/chipsim/work`),
never into the checkout.

Packages (from the build-script headers and `.github/workflows/ci.yml`):

```
sudo apt-get install build-essential git ninja-build pkg-config python3-venv ccache cmake \
  verilator libglib2.0-dev libfdt-dev libpixman-1-dev zlib1g-dev libslirp-dev \
  gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu flex bison bc libssl-dev libelf-dev dwarves \
  libgnutls28-dev uuid-dev python3-dev swig python3-pyelftools u-boot-tools \
  device-tree-compiler cpio rsync unzip file wget python3-pexpect
pip install pyyaml pexpect pytest        # Python 3.12
```

Commands, from the repo root (`make help` lists thin aliases):

```
python -m harness build                  # run every stale scripts/build_*.sh, in dependency order
python -m harness ladder                 # stages 0 -> 4, stop at the first failure
python -m harness run crosscheck --random 50 --seed 7    # directed + 50 random vectors, 5 models
python -m harness inject --all           # planted model bugs and fault injection: which stage catches each
```

One vector by hand (pure Python, runs anywhere):

```
python -m vectors.compile vectors/directed/s4_2_single_transfer.yaml --out build/one --check
python -m vectors.specmodel_runner --vec build/one/s4_2_single_transfer.vec --out build/one.jsonl
python -m tools.regmap decode --trace build/one.jsonl --vec build/one/s4_2_single_transfer.vec
#  ... t=800 irq ch=0 level=1
#  ... t=800 i=11 R CH0.CH_STATUS = 0x00000002: BUSY=0 DONE=1 ERROR=0 ERR_CODE=0 (NONE)
python -m tools.regmap decode 0x144 0x304
#  CH1.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 ERR_CODE=3 (DST_BUSERR)
```

Measured runtimes (`harness/README.md`, `python -m harness ladder --keep-going --random 50
--seed 7 --trace` on the Ubuntu 24.04 WSL2 build host, 4 cores shared with other jobs, builds up
to date): all 8 stages pass in 51.6 s; qtest 3.6 s (18/18), models 14.6 s, crosscheck 13.2 s
(79 vectors x 5 models), baremetal 2.2 s, boot 2.8 s, linux 14.0 s.
QEMU start to Linux shell: 3432 ms median of 3 runs on the same loaded host (`docs/BOOT.md`).

The SystemC and RTL models also build and test natively on macOS (Apple Silicon, Homebrew
Verilator and cmake) with the same scripts; see `docs/bugs/portability.md`.

CI: `.github/workflows/ci.yml` runs the same harness commands in four jobs. It has been written
but not yet run.

## Results

Experiment results are in [RESULTS.md](RESULTS.md).

<!-- RESULTS-SUMMARY -->

| # | Question | Headline | Host |
|---|---|---|---|
| 1 | Do the five models agree? | 2529 vectors x 5 models: 0 divergences (first run: 2 qemu-only memory divergences -> [X1](docs/bugs/experiments.md), fixed as qemu.md Q5 -> re-run clean); 10,029 vectors x 4 models: 0 divergences; coverage 97/97 bins. The cross-check found 12 real problems while the project was built | build host; Mac |
| 2 | What does speed cost in accuracy? | sc-lt is 15x faster than rtl on the large uncontended copy at 0 cycles error; on 4 contended channels every reference-timing model (spec-py, qemu, sc-lt) finishes 75.0% early, sc-at matches rtl to 0 cycles at 10.9x rtl's speed | build host |
| 3 | Does adding channels raise throughput? | No: one channel already keeps the shared bus 97.3-99.99% busy; 1 -> 4 channels adds 0.01-2.74%. Burst length and latency decide throughput (23.5 to 374.7 MB/s); sc-at matched rtl on all 500 channel completions, exactly | Mac (simulated time) |
| 4 | Is the bring-up ladder reliable, and does it localize faults? | 20/20 ladders end to end on the final tree (27.5 s each on average, 25.5 to 31.5 s). Two earlier series were 19/20 each, and each failure was a real tooling bug the experiment found and that was then fixed: a stage-4 abort-test race ([X3](docs/bugs/experiments.md) -> driver.md D7) and a harness false failure in `baremetal` ([X4](docs/bugs/experiments.md)). 6/6 planted model bugs caught by qtest in 1.9-2.8 s; 3/3 device-fault storms caught by bare metal in 64.5-80.0 s | build host |
| 5 | Does real software run cleanly on the platform? | 15,825 dmatest tests on the normal and debug (KASAN, DMA-API debug, lockdep) kernels: 0 failures, 0 splats, 24/24 mid-copy aborts correct; under fault injection 854 of 3031 tests fail, each matched by one driver error. Boot to shell: 2732 ms median of 5 (host clock) | build host |

## Bugs this found

The full log is [docs/BUGS.md](docs/BUGS.md). Some of the more instructive entries:

- **An abort cannot recall write beats the memory already accepted.** The spec said the
  in-flight chunk "writes nothing"; writing the AXI master showed no bus can do that. The spec
  now says those bytes are undefined (4.3). Caught while writing the RTL.
- **A burst cut off by an abort still holds the bus.** RTL finished `s2_2_start_gating` 100 ns
  later than the other models. Root cause: the leftover burst drains before the restart can
  fetch. New spec rule 5.2 "Leftover bursts", and a new `leftover` timing class. Caught by the
  cross-check.
- **Set wins over clear on `IRQ_STATUS`.** A W1C at the instant the hardware sets a bit must not
  clear it, or an interrupt is lost to a racing acknowledge. Added as spec 4.4; 19 directed
  vectors that acknowledged at the set instant had to move 10 ns. Caught while writing the RTL,
  then by the spec model.
- **RTL runner time-model bugs.** The runner charged idle register cycles to vector time (25 of
  29 vectors diverged), then hid the cycles of a draining leftover burst, then let its reported
  clock run backwards. Each caught by the cross-check (RTL-7, RTL-9, RTL-10).
- **The one-write-per-instant generator rule ignored the leftover drain.** 5 of 2000 random
  vectors had the RTL 20-60 ns late. Fix: one shared rule (`vectors/timing_class.py:
  active_write_runs`) used by the generator, compiler and shrinker. Caught by the random
  cross-check.
- **The spec never said how round-robin breaks a same-cycle tie.** Contended vectors had sc-at
  and RTL up to 490 ns apart; a 12-line shrunk repro showed RTL granting the channel started
  that cycle and sc-at the one that asked earlier in the same instant. Spec 5.2 now pins the
  pointer rule and same-cycle competition; the RTL was right and sc-at was fixed (SPEC-9, S5).
  Caught by the random cross-check.

## Repo map

| Path | What |
|---|---|
| `docs/REGISTERS.md` | The hardware spec (registers, operation, timing, reset, changelog) |
| `docs/CONTRACT.md` | Build contract: layout, vector format, time model, cross-check rules |
| `docs/ARCHITECTURE.md` | Deeper tour of how the pieces fit |
| `docs/BOOT.md` | Annotated boot log and stage timeline |
| `docs/BUGS.md`, `docs/bugs/` | Merged bug log, and the per-area originals |
| `docs/INTERVIEW.md` | Questions and answers about the design |
| `spec/`, `tools/regmap/`, `include/` | Machine-readable register map, code generator, generated headers |
| `vectors/` | Spec model, vector compiler, directed vectors, random generator, coverage |
| `qemu/` | QEMU device model, `virt` wiring patches, qtest suite, vector runner |
| `systemc/` | SystemC TLM-2.0 LT and AT models, bus, memory, tests, vector runner |
| `rtl/` | SystemVerilog RTL, Verilator bench, SVA, mutation script, vector runner |
| `baremetal/` | Freestanding AArch64 test: GICv3, PL011, DMA tests |
| `boot/` | TF-A, U-Boot, Linux, Buildroot configs; boot log tools |
| `driver/` | Linux `dmaengine` driver and its test tooling |
| `harness/` | Build, ladder, QEMU launcher, triage, cross-check, inject, report |
| `scripts/` | One build script per component, `versions.env`, boot and dmatest launchers |

## Not covered

- Real silicon, FPGA, or any commercial virtual-platform tool. All numbers are model against
  model.
- Caches and coherency: QEMU does not model caches, and the bare-metal test runs with the MMU
  and caches off. The driver uses the DMA API correctly, but nothing here demonstrates cache
  maintenance.
- Real memory and interconnect behaviour: memory latency is two fixed parameters, there are no
  other bus masters, no DRAM model, no IOMMU use.
- Power management (no runtime or system PM in the driver), clocks, resets beyond soft reset.
- RTOS or any OS other than Linux.
- In the driver: `DMA_MEMCPY` only; no scatter-gather, slave, cyclic or interleaved transfers;
  no hardware chaining of queued transactions; no pause/resume.
- Timing closure, area, analog effects: the RTL is simulation-only.

## Licence

MIT, copyright 2026 Sanjith Shanmugavel (see `LICENSE`), with two exceptions that follow their
upstream projects: the Linux driver in `driver/` is GPL-2.0, as its SPDX tags say, and the QEMU
device, qtest and patches in `qemu/` are GPL-2.0-or-later, as QEMU is.
