# Architecture

How ChipSim is put together, and the trade-off behind each piece. The hardware is specified in
`docs/REGISTERS.md`; the build contract (vector format, time model, runner interface) is
`docs/CONTRACT.md`. This page explains how they are used.

## 1. The spec drives everything

There are two sources of truth, kept consistent by a tool:

- `docs/REGISTERS.md`: the prose spec. Registers, the chunk rule (4.1), the chain walk (4.2),
  abort (4.3), same-instant ordering (4.4), what software must not rely on (4.5), reference
  timing (5.1), contention and leftover bursts (5.2), reset (6), counters (7), platform (8).
- `spec/chipsim_dma.yaml`: the same register map as data.

The rule from the top of REGISTERS.md: when two models disagree, fix the spec text first, then
the models. Every such fix bumps a changelog line. Three rounds of clarification happened
(`docs/BUGS.md`, "Spec changes these forced"): one from writing the YAML, one from writing the
RTL, one from the cross-check.

## 2. Register codegen (`tools/regmap/`)

`model.py` loads and validates the YAML: unknown keys, overlapping fields, bad bit ranges, reset
values that do not fit, and block invariants such as "CAPS fields match NUM_CH, MAX_BURST,
ADDR_BITS and BUS_BYTES" and "`CH_DESC_HI` implements exactly ADDR_BITS - 32 bits".
`symbols.py` decides every generated name once. From that one symbol table come:

| Output | Used by |
|---|---|
| `include/chipsim_dma_regs.h` (`gen-c`) | QEMU model and qtest, SystemC, bare-metal test, Linux driver |
| `include/chipsim_dma_pkg.sv` (`gen-sv`) | RTL |
| `tools/regmap/generated/` Python module (`gen-py`) | spec model, vector tools, decoder |
| markdown tables, `check-docs` | keeps REGISTERS.md tables equal to the YAML |
| `decode` | registers, descriptors, `.jsonl` results and text traces (used by triage) |

`python -m tools.regmap check` fails if a generated file is stale. A golden test
(`tools/regmap/tests/test_golden_header.py`) freezes the 89 macros of the original header: names
may be added, never renamed. The driver adds `static_assert`s that its descriptor struct
matches the generated offsets (`driver/chipsim-dma.c`).

Trade-off: the generator is strict and small rather than general. It knows this block's
invariants. That is the right size for one block, and it caught nothing wrong in the seeded
header, but it produced the first three spec clarifications.

## 3. The five models

All five implement the same spec. They differ in what they spend effort on.

**spec-py (`vectors/specmodel.py`).** REGISTERS.md as readable Python: event-driven over integer
nanoseconds, reference timing (5.1) per channel, the same-instant rule (4.4), and tracking of
undefined bytes (4.3, 6). It is the oracle for vector expectations (`vectors.compile --check`)
and the cross-check's reference column. Trade-off: no contention at all, so it cannot judge
multi-channel timing.

**QEMU (`qemu/hw/dma/chipsim_dma.c`).** A sysbus device wired into `virt` at `0x0B00_0000`, SPIs
12..15 (patch 0002). Nothing is simulated while time passes. Each busy channel stores which step
of the chain walk it is in (fetch, decode, chunk read, chunk write) and when it ends. Every
register access and every timer callback first replays all steps that ended at or before now,
each at its own timestamp (`ch_catch_up`), so reads return exactly what 5.1 says. One timer is
armed for the next instant `IRQ_STATUS` can change (`ch_predict`), plus once per descriptor at
the end of its fetch, so the next descriptor is never guessed. A single-descriptor copy of any
size costs two timer callbacks. Trade-off: exact per-channel timing at almost no cost, but no
contention, and source bytes are read when the model catches up, not at the simulated read
instant (open question in `docs/bugs/qemu.md` item 3). It also offers fault injection
(`fault-kind`, `fault-rate`, `fault-seed`) and full migration state.

**SystemC LT (`systemc/src/dma_lt.cpp`).** TLM-2.0 `b_transport` with a `tlm_quantumkeeper` per
channel and DMI into RAM. The chain walk is written once in `DmaEngine::walk_chain`
(`systemc/src/dma_engine.cpp`); LT and AT only implement four primitives (`bus_read`,
`bus_write`, `elapse`, `sync`). LT syncs before every `IRQ_STATUS` change and every exit from
`BUSY`, so interrupts, status and `PERF_CYCLES` are exact for any quantum. With a quantum larger
than one 10 ns cycle, progress registers read while busy run ahead by up to one quantum.
Trade-off: speed for mid-flight visibility. DMI pointers are invalidated by `Bus::set_latency`,
because each grant carries the latency the bus had when it was given.

**SystemC AT (`systemc/src/dma_at.cpp`).** Four-phase `nb_transport` with PEQs. The four channels
share one master port through an arbiter (`DmaAt::acquire_port`) that decides only after all
activity at the current instant has settled, round-robin as 5.2 now pins it: after a grant to
channel `g` the pointer moves to `(g + 1) mod 4`, reset to 0 by SOFT_RESET, and every request
raised in the same cycle competes, including the first fetch of a START written at that instant.
Because the testbench applies a register write at T only after the hardware's own activity at T,
a START could arrive after a grant was already made at T; `DmaAt::preempt_same_instant_grant`
takes such a grant back if the newcomer has priority (bug S5). A burst holds the bus from grant
to last beat. On ABORT, a queued request leaves the queue, but a burst
already on the bus stays until its last beat (5.2), except one granted at the very instant of
the abort, which has not used a cycle (`Bus::cancel`, bug S4). Trade-off: burst-level, not
beat-level, timing; slower than LT.

**RTL (`rtl/src/*.sv`, Verilator).** AXI4-Lite register slave (`csdma_regs.sv`), a per-channel
descriptor-walk FSM with a 16 x 64-bit chunk buffer (`csdma_channel.sv`), a round-robin arbiter
whose pointer moves past the winner on each accepted burst (`csdma_arbiter.sv`), and one shared
AXI4 master issuing INCR bursts of 1..16 beats (`csdma_axi_master.sv`). SVA check AXI payload
stability, no burst crossing 4 KiB, at most one burst outstanding, one-hot status, chunk
geometry and the interrupt equation of 2.1. The unit tests print a 24-row timing table against
the 5.1 formula, every row with zero delta (`rtl/README.md`). Trade-off: the slowest model and the only one
that is cycle-true, so it is the timing reference under contention. It cannot recall a burst
(SPEC-5 in `docs/BUGS.md`).

## 4. Vectors and the time model

One vector set drives every model (CONTRACT.md "Vector format"). Authors write YAML
(`vectors/directed/`, 29 vectors named by spec section); `vectors/compile.py` turns each into a
flat `.vec` file and an expectation sidecar. `vectors/gen.py` writes random vectors in four
profiles (`single`, `contended`, `leftover`, `mixed`), and `vectors/coverage.py` fills 97
functional bins. Every runner (`qemu/run_vec.py`, `chipsim_sc_vec`, `chipsim_rtl_vec`,
`vectors/specmodel_runner.py`) has the same command line and writes JSON lines with integer-ns
timestamps.

**The vector owns time.** `W`, `R`, `MW`, `MF` and `MR` take zero vector time; only `ADV` and
`WAIT` move it. That is natural for QEMU (qtest clock), SystemC (between `sc_start` calls) and
the spec model. The RTL cannot do a zero-time register access: an AXI4-Lite write takes one
cycle, a read two.

**Why idle time is free.** While no channel is `BUSY` and no burst is on the bus, nothing
observable depends on time. So the RTL runner performs ops issued while idle as real bus
accesses but freezes its reported clock, and the `START` accept edge becomes vector time "now".
Without this rule 25 of 29 directed vectors diverged (RTL-7).

**Why a leftover burst is not idle.** After an ABORT or SOFT_RESET, a burst already on the AXI
bus keeps draining. The engine has no `BUSY` channel, but the bus is occupied and the next fetch
will wait for it, so cycles spent during the drain are observable. Hiding them made the RTL
restart look early (RTL-9). Idle now means no channel `BUSY` and the master's `bus_busy` low.

**While busy,** the RTL reads through a zero-time debug port that uses the same `reg_read()` as
the bus slave, and each write costs one real cycle. That is why vectors may issue at most one
write per instant while the engine is active (`vectors/timing_class.py:active_write_runs`,
enforced by the generator, the compiler and the shrinker). With that rule, no RTL record can be
more than one cycle off.

## 5. What the cross-check compares (`harness/crosscheck/compare.py`)

Every model is compared with the first one listed (normally spec-py) and with the sidecar
expectations.

| Compared | How | Why |
|---|---|---|
| Every `R` value, every `MR` hash, `WAIT` timeout flag and lines, per-channel irq level sequence | exact | Data and the order of a channel's interrupt edges are the functional contract; any difference is a bug somewhere |
| Event times of `R`, `WAIT`, irq edges | 0 ns among spec-py, QEMU, LT, AT; 10 ns (one cycle) for any pair with rtl | The four reference-timing models implement the same formula; the RTL's register writes while busy cost one real cycle |
| `PERF_CYCLES` reads | within the pair's tolerance in cycles | A one-cycle shift of START or ABORT shifts the counter by the same amount |
| Contended vectors | timing-dependent reads skipped, no times compared; sc-at vs rtl differences go to `timing_contended_report` (0 ns max on both experiment-1 runs, RESULTS.md section 1) | 4.5 leaves interleaving open; only AT and RTL model contention |
| `leftover` vectors | exact within the reference-timing group; report-only (`timing_leftover_report`) when sc-at or rtl is involved | By 5.2 only contention models show the drain delay |
| Order of irq edges between different channels within tolerance | not compared | Spec does not order them |

Data gets no tolerance because there is no legitimate reason for two correct models to copy
different bytes; where the spec allows different bytes (the in-flight chunk after an abort), the
vector tools refuse to read them back. Time gets a tolerance only where the contract explains
exactly where the difference comes from, and the tolerance was tightened from 50 ns to 10 ns once
that explanation was complete (commit 1507660). Each divergence writes a bundle (vector,
sidecar, every model's output, decoded report), and `python -m harness.crosscheck.shrink`
delta-debugs a diverging vector to a minimal repro.

## 6. The harness (`harness/`)

- **Staleness (`build.py`).** Each component's hash covers every input file's path and content,
  its `versions.env` lines, the command line and the hashes of its dependencies, compared with
  `$CHIPSIM_WORK/stamps/<name>.json`. Content, not mtime: a changed patch rebuilds, `touch` does
  not. This is what caught bug H4 (a binary built from an old patch).
- **Launcher (`qemu.py`, `qmp.py`).** Every guest run gets a QMP socket, so a failing guest is
  stopped and inspected, not killed. Two clocks: a wall-clock timeout and a no-output watchdog.
  No output for N seconds is a `hang`; output past the deadline is a `timeout`; QEMU dying is a
  `crash`.
- **Ladder (`ladder.py`, `stages.py`).** Eight stages, each gating the next; later stages are
  recorded `not-run, blocked by <stage>`.
- **Triage (`triage.py`).** On failure: a one-line diagnosis, boot stages seen with times, every
  CPU's PC and LR symbolized against the boot chain's ELFs, the DMA window read through the
  monitor and decoded, the last 200 trace events decoded, `info registers`, `info qtree`/`mtree`
  excerpts and the console tail.
- **Inject (`inject.py`, `mutations/`).** Six one-line QEMU model mutations and five fault
  scenarios, each climbed through the ladder to record which stage catches it.

Every run writes `results/<suite>/<UTC ts>/summary.json` (schema in `harness/README.md`).

## 7. Boot flow, exception levels and memory map

QEMU `virt` with `secure=on,virtualization=on,gic-version=3`, 2 x Cortex-A57, 1 GiB
(`scripts/run_boot.sh`):

```
BL1 (EL3, flash) -> BL2 (S-EL1) -> BL31 (EL3, resident) -> U-Boot (BL33, NS-EL2)
   -> Linux (entered at EL2, runs at EL1, hyp stub at EL2) -> BusyBox (EL0)
   or -> bare-metal test via `go 0x41000000` (EL2, MMU and caches off)
```

The SPSR values TF-A prints show it: BL2 entered with `0x3c5` (EL1h, secure), BL31 with `0x3cd`
(EL3h), U-Boot with `0x3c9` (EL2h). BL31 stays resident and answers SMCs: PSCI (`CPU_ON` for the
second core, `SYSTEM_OFF`) and SMCCC queries. The device tree is generated by QEMU at
`0x4000_0000`, gets a `/psci` node from BL2, is used by U-Boot as its control tree, copied and
fixed up (`/chosen`) by `booti`, and passed to Linux in `x0` (`docs/BOOT.md`).

Non-secure DRAM layout (`boot/README.md`):

| Address | What |
|---|---|
| `0x4000_0000` | Device tree from QEMU (+ `/psci` from BL2) |
| `0x4010_0000`..`0x4020_0000` | U-Boot pre-relocation stack and early malloc |
| `0x40C0_0000` | U-Boot boot script; `bootcmd = source 0x40c00000` |
| `0x4100_0000` | Bare-metal test (bare-metal mode only) |
| `0x4200_0000` | Linux `Image`, run in place |
| `0x4800_0000` | initramfs as a U-Boot ramdisk image |
| `0x6000_0000` | U-Boot as loaded by BL2 (BL33 entry) |
| top of RAM | relocated U-Boot, its DTB copy, final DTB and initrd copies |

Secure firmware lives outside DRAM (secure SRAM at `0x0E00_0000`). The DMA block is at
`0x0B00_0000`; its interrupt lines are SPI 12..15, which are GIC INTIDs 44..47.
