# Defending ChipSim: questions and answers

Answers in my own words, each pointing at the file or bug that backs it. "(verify)" marks a
statement that comes from general knowledge, not from this repo, and should be checked against
the named standard or document before I lean on it.

Bug IDs refer to `docs/BUGS.md`.

---

## 1. Why keep a fast functional model and a slower timed model?

**Answer.** They answer different questions, and no single model is both fast enough to boot
Linux and accurate enough to settle a timing argument. In ChipSim the QEMU device
(`qemu/hw/dma/chipsim_dma.c`) is the fast one: it runs TF-A, U-Boot, the bare-metal test and
Linux with `dmatest`, and it only does work when software looks at a register or an interrupt
could change. The RTL (`rtl/src/`) is the slow, cycle-true one: it is the timing reference
under bus contention (REGISTERS.md 5.2). SystemC LT and AT sit in between: LT for fast
architecture sweeps, AT for burst-level contention. The spec model (`vectors/specmodel.py`) is
the executable spec all of them are checked against. What makes the set useful is that they are
cross-checked from one vector set, so I know where each one is trusted: data is exact
everywhere, single-channel timing is exact in all of them, and only AT and RTL are expected to
agree under contention. The leftover-burst bug (SPEC-8) is a good example: only the RTL showed
it, because only the RTL models a burst that cannot be recalled, and the fast models were right
by their own contract.

**Follow-ups.**
- *Why not just use the RTL for everything?* It cannot boot software at a useful speed, and
  firmware teams need something months before the RTL is stable. QEMU booted to a Linux shell in
  3432 ms median on our host (`docs/BOOT.md`).
- *Then why not just QEMU?* It has no contention: four busy channels each finish as if alone.
  The `--bench` example in `systemc/README.md` shows LT finishing at 742400 ns and AT at 2964480
  ns for the same 4-channel workload; a performance question asked of the wrong model gets a 4x
  wrong answer.
- *How do you keep them from drifting?* One spec, one generated register header, one vector set,
  and a cross-check that runs in the ladder (`harness/stages.py`).

**What I do not know.** How production teams split this in practice (for example whether they
keep an AT model at all or go from LT straight to RTL or emulation), and how large their models'
speed gap is. I have not measured the speed of each model here in a controlled way; those
numbers belong in RESULTS.md.

---

## 2. LT vs AT in TLM-2.0, temporal decoupling, the quantum, and DMI

**Answer.** Both styles use the TLM-2.0 generic payload. LT uses the blocking `b_transport`: one
call per transaction that returns with a time annotation. AT uses `nb_transport_fw/bw` with
phases (`BEGIN_REQ`, `END_REQ`, `BEGIN_RESP`, `END_RESP`), so a transaction can wait for the bus
and other transactions can be in flight; that is how `DmaAt` models bus occupancy and
round-robin arbitration (`systemc/src/dma_at.cpp`, `systemc/src/bus.cpp`). Temporal decoupling
means an LT initiator runs ahead of simulated time with a local offset and only yields
(`wait()`) when the offset reaches the global quantum (`DmaLt::sync_if_needed` with a
`tlm_quantumkeeper`). That removes context switches and events, which is where LT gets its
speed. What it trades away is visibility of intermediate state: with a 1 us quantum,
`CH_BYTES_DONE` is already non-zero 10 ns after START while the reference says 0 until 440 ns
(`lt_large_quantum`). I kept interrupts, status and `PERF_CYCLES` exact anyway by forcing a sync
before every `IRQ_STATUS` change and every exit from `BUSY` (`DmaEngine::walk_chain`). DMI
(direct memory interface) hands the initiator a raw pointer into the target's memory so it can
`memcpy` instead of calling `b_transport`. A DMI grant must be invalidated whenever what it
promised stops being true: the memory goes away or remaps, or, in this platform, the latency it
carries changes, so `Bus::set_latency` calls `invalidate_direct_mem_ptr` on every initiator.

**Follow-ups.**
- *What broke around DMI?* S1: calling the invalidation during elaboration crashed, because a
  `multi_passthrough_target_socket` binds only at the end of elaboration. Fix: skip it during
  `SC_ELABORATION`.
- *How does LT handle ABORT if it ran ahead?* `DmaLt::sync` also waits on a wake event, so the
  abort instant is exact. Data written ahead inside the quantum stays written; the chunk being
  waited on is undone from a pre-image saved with debug transport (`DmaLt::bus_write`).
- *Why does AT arbitrate only after the instant settles?* So every channel that wants the port at
  time t competes, whatever delta cycle it asked in (`sc_pending_activity_at_current_time`).

**What I do not know.** The exact semantics of every optional phase and of
`tlm_sync_enum` return paths beyond what I used (verify against IEEE 1666-2023). How commercial
platforms choose the quantum in practice.

---

## 3. How does the cross-check decide two models agree?

**Answer.** Every model runs the same `.vec` file and writes JSON lines (CONTRACT.md). The
harness compares each model to the reference column, normally spec-py
(`harness/crosscheck/compare.py`). Exact: every register read value, every memory hash (FNV-1a
64 over the bytes), every `WAIT` result, and each channel's sequence of interrupt edges. With a
tolerance: the times of reads, `WAIT` returns and irq edges: 0 ns among spec-py, QEMU, LT and AT,
and 10 ns (one bus cycle) for any pair with the RTL (`harness/crosscheck/models.py`,
`RTL_TOL_NS`). Data has no tolerance because two correct models cannot copy different bytes;
where the spec allows different bytes (an aborted in-flight chunk, 4.3), the vector tools refuse
to read them back. Time has a tolerance only because the RTL cannot do a zero-time register
write: each write while the engine is active costs one real cycle. The vector owns time:
register ops are zero time, only `ADV` and `WAIT` move it. While the engine is idle nothing
depends on time, so the RTL runner does those ops for free. But a leftover burst draining after
an abort is not idle, because the next fetch waits for it. Vectors that restart inside that
window are in the `leftover` class: exact within the reference-timing models, report-only
against AT and RTL, data still exact everywhere.

**Follow-ups.**
- *Why one cycle and not more?* The tolerance was 50 ns, then tightened to 10 ns once the
  generator guaranteed at most one active-time write per instant (V-9, V-10, commit 1507660).
- *What about contention?* Timing-dependent reads are skipped and no time is compared; sc-at vs
  rtl differences go to `timing_contended_report`. Spec 4.5 leaves interleaving open.
- *What happens on a divergence?* A bundle with the vector, sidecar, every model's output and a
  decoded report, and `python -m harness.crosscheck.shrink` reduces it to a minimal repro.
- *How do you know the cross-check catches anything?* `harness inject` plants six one-line
  QEMU bugs. In a run where the qtest stage was tolerated (bug H7), the cross-check caught all
  six about 5 s into the ladder. Now that qtest passes 18/18, a named qtest assertion catches
  each one first, within 3 s (`harness/README.md`).

**What I do not know.** Whether a one-cycle tolerance would survive a bus interface with
variable register latency; I have only one RTL bus interface.

---

## 4. What can a qtest catch that a booted OS cannot, and the reverse?

**Answer.** A qtest (`qemu/tests/qtest/chipsim-dma-test.c`) drives the device directly through
QEMU's test protocol, with the virtual clock in my hand. It can stop at an exact nanosecond and
read registers there: `test_chain` steps to one ns before a descriptor boundary, checks
`CH_DESC_COUNT` is 0, steps one more and checks it is 1. It can hit same-instant races on
purpose, migrate a transfer mid-chunk and check the remaining latency, and see interrupt lines
directly. A booted OS cannot place a register access at an exact instant; on a loaded host it
could not even keep up with the engine without `-icount` (BM3). The reverse: an OS exercises
everything around the device: the `virt` wiring and device tree, the GIC routing to a CPU,
the firmware's exception levels, two CPUs racing on one `IRQ_STATUS`, real kernel clients
(`dmatest`) with their own expectations, and the kernel's checkers (KASAN, DMA-API debug,
lockdep). D3 is an example only the OS run could find: `dmatest` calls
`dmaengine_terminate_sync()` when a thread fails, which kills other threads' transfers on the
same channel.

**Follow-ups.**
- *Did the qtest itself have a bug?* Yes, Q4/H7: `chain` and `migration` acknowledged at the set
  instant, which spec 4.4 says must not clear the bit. Every ack now comes at least 10 ns later,
  a new `same-instant` qtest checks set-wins directly, and the suite passes 18/18.
- *What did smoke catch that nothing else did first?* H4: QEMU aborted at machine creation
  (duplicate QOM property), so no test could run at all; the smoke stage named it.
- *Where does bare metal fit?* Between them: real CPU, GIC and exception path, but no OS, so
  failures point at the device or firmware, not the driver.

**What I do not know.** How qtest scales to whole-SoC tests in larger projects; I have used it on
one device.

---

## 5. Walk the boot chain

**Answer.** QEMU `virt` with `secure=on,virtualization=on`, Cortex-A57 x2. The cores reset at
EL3 in BL1, TF-A's boot ROM stage in flash. BL1 loads BL2 into secure SRAM and enters it with
`SPSR = 0x3c5`, which is EL1h: BL2 runs at S-EL1. BL2 adds a `/psci` node to the device tree QEMU
left at `0x40000000`, loads BL31 into secure SRAM and U-Boot (BL33) to `0x60000000`, and asks BL1
by SMC to jump to BL31 (`SPSR = 0x3cd`, EL3h). BL31 initialises the GICv3 secure side and exits
to U-Boot with `SPSR = 0x3c9`: EL2h, non-secure. BL31 is the only firmware that stays resident:
it answers SMCs for PSCI (`CPU_ON` for the second core, `SYSTEM_OFF` at power-down) and SMCCC
queries. U-Boot takes the tree at `0x40000000` as its control tree (`devicetree: board`),
relocates, runs the script at `0x40c00000`, and `booti` copies the tree, fixes up `/chosen`
(bootargs, initrd range) and passes the copy at `0x7d099000` to Linux in `x0`. Linux reports
`CPU: All CPU(s) started at EL2`; the A57 has no VHE, so it leaves a hyp stub at EL2 and runs at
EL1, userspace at EL0. Every value here is from the annotated log in `docs/BOOT.md`.

**Follow-ups.**
- *How do you know the EL?* Decode M[3:0] of the SPSR TF-A prints, and the kernel's own line. B3
  was found exactly that way: without `virtualization=on`, BL31 printed `0x3c5` and Linux ran at
  EL1.
- *Where is the DMA node from?* QEMU generates `dma@b000000` (patch 0002); the `boot` stage reads
  `compatible` back from `/proc/device-tree/dma@b000000`.
- *What is slowest?* Linux init (1313 ms median) and Buildroot's rc scripts (1520 ms); in U-Boot
  most time is CFI flash probing (`docs/BOOT.md`, loaded host).

**What I do not know.** TF-A internals beyond the log: for example the exact BL2-to-BL1 SMC
handoff mechanism in code, or how a production platform uses BL32 (secure OS), which we do not
load (verify against TF-A docs).

---

## 6. How does the ladder localize a failure? What is in the triage bundle?

**Answer.** Each stage adds one layer on what the previous one proved (`harness/stages.py`):
`spec` (documents, register map, vectors agree), `smoke` (one model's register file), `qtest`
(its behaviour), `models` (SystemC and RTL alone), `crosscheck` (agreement across five
models), `baremetal` (firmware plus device, no OS), `boot` (firmware plus device tree), `linux`
(driver under Linux). The climb stops at the first failure, so "stage N failed, N-1 passed"
names the layer. The inject experiment tests that claim (`harness/README.md`): each of the six
planted QEMU bugs is caught at `qtest`, the cheapest stage that can see it, within 3 s; the three
bus-error-storm scenarios fail at `baremetal`; and the two control scenarios (recovery firmware,
Linux driver in fault mode) pass. In an earlier `--keep-going` run, mut-01 failed bare metal
while `boot` and `linux` passed, because the driver does not exercise abort accounting. On a failure, `harness.triage.collect()` writes `triage.md` (one-line
diagnosis, boot stages seen with times, every CPU's PC and LR symbolized to function and line,
the DMA registers decoded, the last trace events decoded, the console tail), plus
`registers.txt`, `device-regs.txt`, `qmp-status.json`, `qtree.txt`, `mtree.txt`,
`console-tail.txt` and `trace-tail.txt`. The guest is stopped through QMP, not killed, so this
state still exists.

**Follow-ups.**
- *Hang vs timeout?* No output for N seconds is a hang (watchdog); output past the deadline is a
  timeout; QEMU exiting is a crash. Different causes, different first steps.
- *A triage bug you fixed?* H3: a BL31 PC was symbolized inside `bl1.elf` because BL1's BSS sits
  next to BL31 in secure SRAM. Fix: text-symbol spans only, nearest symbol wins.
- *Why content-hash staleness?* H4: the binary had been built from an old patch; mtime would not
  have shown it.

**What I do not know.** How the ladder would scale to many blocks, where several stages could
fail for unrelated reasons at once.

---

## 7. What can a virtual platform not tell you that silicon will?

**Answer.** Anything the models leave out. Caches: QEMU does not model them, and the bare-metal
test runs with the MMU and caches off, so a missing cache clean or invalidate in a driver would
pass here and fail on hardware. Real memory and interconnect timing: our memory latency is two
fixed parameters (`LAT_RD`, `LAT_WR`), there are no other bus masters, no DRAM refresh or page
effects, no QoS. Real contention between the DMA and CPUs, or with other devices. Timing
closure, clock-domain crossings and analog effects: the RTL has only ever run in Verilator.
Power and thermal behaviour. Silicon errata and manufacturing defects. And the spec itself: if
the spec is wrong about what the hardware team will build, every model agrees with the wrong
thing. Our timing numbers compare models with each other and with the spec, never with
hardware.

**Follow-ups.**
- *Then what is it worth?* It shakes out spec ambiguities (ten in `docs/BUGS.md`), driver logic,
  firmware sequences and test infrastructure before silicon, which is where most of our bugs
  were.
- *How would you get closer?* Run the RTL under emulation or on an FPGA with the same software,
  and add a cache and interconnect model; none of that is in this repo.
- *Did anything here depend on missing caches?* The bare-metal test avoids the issue by running
  with the MMU off (Device-nGnRnE accesses, `DSB` before START). The driver uses the DMA API, but
  nothing demonstrates that its cache maintenance is right.

**What I do not know.** How large the gap typically is between virtual-platform and silicon
performance numbers for a DMA engine like this.

---

## 8. DMA basics, as used in the driver

**Answer.** Software builds a chain of 32-byte descriptors (`src`, `dst`, `len`, `flags`,
`next`), points a channel at the head and writes START; the engine walks the chain (spec 3, 4.2).
My driver (`driver/chipsim-dma.c`) uses one descriptor per transaction, flagged `LAST`, and runs
queued transactions one at a time per channel: the interrupt handler completes the active one
and starts the next. Residue is how many bytes are left: `csdma_tx_status` computes
`len - CH_BYTES_DONE` for the active transfer and `len` for a queued one, with burst granularity
because `CH_BYTES_DONE` grows per chunk. Coherent mappings are for memory both CPU and device
access while the mapping lives, like descriptors; streaming mappings are for data buffers and
need explicit ownership hand-offs (`dma_sync_single_for_cpu/for_device`), as the abort test does
with `dma_map_page`. The descriptors come from a per-channel `dma_pool` because they are small,
must be 32-byte aligned (`CSDMA_DESC_ALIGN`), and are allocated in `prep` with `GFP_NOWAIT`; a pool
gives cheap aligned coherent objects instead of a page per descriptor. `copy_align =
DMAENGINE_ALIGN_8_BYTES` tells clients the hardware rejects unaligned `src`/`dst` (`ADDR_ALIGN`),
and `prep` returns NULL for a misaligned request. `terminate_all` races completion: the chain can
finish at the instant `ABORT` is written (then ABORT is ignored, 4.4, and `DONE` is pending) or be
aborted (`ERR`). Either way, once `BUSY` is 0 nothing new can be raised, so `csdma_abort` clears
all the channel's `IRQ_STATUS` bits under `vc.lock`, and a handler spinning on that lock then
sees nothing and returns `IRQ_NONE`.

**Follow-ups.**
- *Was the race seen for real?* Yes, in the D3 QEMU trace: the chain finished before `ABORT`,
  `ABORT` was ignored, and `terminate_all` cleared the stale `DONE` (`IRQ_STATUS <- 0x00010101`).
- *How is the abort tested?* `driver/test/chipsim-dma-abort-test.c` aborts a 4 MiB copy mid-flight,
  checks `dst[0, D)` equals src, skips the undefined in-flight 128-byte chunk, checks the rest
  untouched, then runs a fresh copy. With the `ABORT` write removed from `terminate_all`, every
  channel fails.
- *Why not chain queued transactions in hardware?* Per-descriptor completion would need `DESC`
  interrupts and `CH_DESC_COUNT` bookkeeping; not worth it for this stage (`driver/README.md`).

**What I do not know.** The driver's README admits the test cannot force the abort's `ERR`
interrupt to arrive late on the other CPU, after the next START; removing the clear still
passes. I also have not used an IOMMU here, so I have not seen how mappings behave through one.

---

## 9. The RTL: AXI, 4 KiB, abort, arbitration, set-wins

**Answer.** The register slave is AXI4-Lite: single 32-bit transfers, no bursts, which is all a
register file needs (`csdma_regs.sv`). The master is full AXI4: INCR bursts of 1..16 beats of 64
bits, 40-bit addresses (`csdma_axi_master.sv`). A burst must not cross a 4 KiB boundary; AXI
forbids it so a burst never spans two slaves or pages (verify against the AMBA AXI spec). The
spec's chunk rule `n = min(B, rem, 4096 - s%4096, 4096 - d%4096)` guarantees it, and an SVA
checks every AR and AW. An abort cannot recall a burst because AXI has no cancel: once the
address is accepted, the burst must complete, and write beats the memory accepted are written.
The RTL fails the channel on the edge of the ABORT write, drains the orphan with `WSTRB = 0` on
beats not yet presented, and drops its response; that forced spec 4.3 to say the in-flight
chunk's bytes are undefined (SPEC-5), and the drain delaying the next fetch became 5.2
(SPEC-8). Arbitration is round-robin: the grant is combinational from requests and a pointer,
and the pointer moves past the winner when the master accepts a burst (`csdma_arbiter.sv`), reset
to channel 0 by soft reset. Set-wins is one line: `irq_status_q <= (irq_status_q & ~irq_clr) |
irq_set`, so a bit set on the same edge as a W1C survives.

**Follow-ups.**
- *How do you know the RTL is right?* SVA in every simulation, self-checking unit tests (18 tests
  / 4464 checks in the last recorded run), a timing table equal to the 5.1 formula on every row,
  and six planted RTL mutants all caught (`rtl/tests/mutants.sh`, after fixing RTL-6).
- *Lint findings?* RTL-1 (MULTIDRIVEN from tasks writing `*_d`), RTL-2 (false comb loop at block
  granularity), RTL-3 (async reset with synchronous SVA).
- *Did RTL and AT ever disagree on arbitration?* Yes, SPEC-9 / S5: on a same-cycle tie the RTL
  granted channel 1 and AT channel 0. The spec was silent; it now pins the pointer rule and
  same-cycle competition, which matches the RTL, and AT was fixed. The contended sc-at vs rtl
  report is now 0 ns max on both experiment-1 runs (RESULTS.md).

**What I do not know.** Outstanding-transaction AXI features (IDs, out-of-order responses,
multiple outstanding bursts): the master allows one burst at a time. I have not synthesised the
RTL, so I cannot speak to area or timing.

---

## 10. Interrupts end to end

**Answer.** Each channel has one level-high line. It is high exactly when `(IRQ_STATUS &
IRQ_MASK)` has any of that channel's `DONE`, `DESC` or `ERR` bits (spec 2.1). On `virt` the lines
are SPI 12..15, which the GICv3 numbers INTID 44..47 (SPIs start at 32). In bare metal
(`baremetal/gic.c`, `baremetal/dma.c`) the GIC is set up for Group 1, the CPU interface is the
system-register one, and at EL2 `HCR_EL2.IMO` routes IRQs to EL2. `gic_handle_irq` reads
`ICC_IAR1_EL1`, calls the per-INTID handler, writes `ICC_EOIR1_EL1`, and loops until the IAR returns a special INTID (1020 or above:
nothing pending).
`dma_irq_handler` reads `IRQ_STATUS`, keeps only its channel's bits, writes them back (W1C), so
the line drops before the EOI. In Linux the device tree gives three cells per interrupt with
level-high flags; the GICv3 driver maps them (virq 21..24 in `/proc/interrupts`, GIC 44..47), and
`csdma_irq` does the same read, mask-to-own-channel, write-back-exactly-those-bits under the
channel's `vc.lock`, then completes the transfer and starts the next. Writing back only the bits
it saw, only its own channel's, is what makes it safe on two CPUs: it cannot clear another
channel's pending `DONE`, and set-wins means a new event at the ack instant is not lost.

**Follow-ups.**
- *Why level, not edge?* The line stays high while anything is pending, so a second event
  before the ack is not lost; the handler runs again.
- *How is the line tested?* `w1c_line/chN` in bare metal watches the line at the GIC with IRQs
  masked at the CPU: masked status keeps it low, writing `IRQ_MASK` raises it, a partial W1C keeps
  it high, the last W1C drops it.
- *What if a line is high with no bit set?* The bare-metal handler disables the INTID after a
  storm limit instead of livelocking.

**What I do not know.** The details of Linux's split EOI/deactivate mode for GICv3, which the boot
log shows is in use (`GICv3: Using split EOI/Deactivate mode`) (verify in
`drivers/irqchip/irq-gic-v3.c`).

---

## 11. What was the hardest bug?

**Bug 1: the leftover burst (SPEC-8, then S4, RTL-9, RTL-10).**
- *Symptom.* After fixing the RTL runner's time model (RTL-7), 28 of 29 directed vectors agreed.
  `s2_2_start_gating` did not: RTL finished at 6830 ns, every other model at 6730 ns,
  `PERF_CYCLES_LO` 672 vs 662. All data was identical.
- *How found.* The cross-check, then reading the RTL trace: the vector does ABORT+START 26 cycles
  into a chunk, while its write burst is on the bus.
- *Root cause.* AXI cannot recall that burst, so the restarted chain's first fetch waits ten
  cycles for it. The spec said the fetch begins at the START write, which no real bus can do.
- *Fix.* Spec 5.2 gained "Leftover bursts"; AT was changed to keep an on-bus burst until its last
  beat; the vector tools got a `leftover` timing class. Then random leftover vectors showed AT up
  to 170 ns late: AT kept a burst granted at the abort instant itself (S4). Then the RTL runner
  was hiding drain cycles as "idle" (RTL-9), and after that fix its clock ran backwards (RTL-10).
- *Spec change.* REGISTERS.md 5.2, and CONTRACT.md: a draining leftover burst is not idle.

**Bug 2: the round-robin tie-break (SPEC-9, S5).**
- *Symptom.* Contended vectors are timing-free for the reference models, but sc-at and RTL both
  model contention, so their times go to a report. After removing a multi-write effect (V-11),
  47 of 500 seed-7 contended vectors still had sc-at and RTL more than 50 ns apart; on the
  2000-vector seeds 7 and 11 the report maxed at 320 and 490 ns.
- *How found.* The random cross-check's contended timing report, then shrinking to a 12-line
  vector: channel 0 starts at 0, channel 1 is started at 80 ns, the same cycle channel 0's
  decode ends and its first chunk read wants the bus. RTL: ch1 irq at 140 ns, `PERF_CYCLES` 32.
  sc-at: ch1 at 200 ns, `PERF_CYCLES` 38. Starting channel 1 at 50-70 or 90-120 ns gave identical
  results, so it was a tie at one instant.
- *Root cause.* The spec said only "round-robin, starting from channel 0 after reset". It did
  not say where the pointer moves or whether a START written in a cycle competes with requests
  raised earlier in that cycle. The RTL let them compete and the pointer favoured channel 1. In
  AT, the testbench applies a register write at T after the hardware's own activity at T (4.4),
  so the arbiter had already granted channel 0 before channel 1's START existed.
- *Fix.* Spec first: 5.2 now says the pointer moves to `(g + 1) mod 4` after a grant to `g`, and
  all requests raised in one cycle compete together, including a START accepted in that cycle.
  That is what the RTL did. AT got `DmaAt::preempt_same_instant_grant`: a same-instant request
  with priority takes back a grant that has not used a bus cycle yet. Tests
  `same_instant_start_competes` and `vec_at.same_instant_start`.
- *Spec change.* REGISTERS.md 5.2 and its changelog line. Afterwards the contended sc-at vs rtl
  report is 0 ns max on both experiment-1 runs (RESULTS.md section 1).

**Follow-ups.**
- *What did you learn?* Most hard bugs were in the shared time model and the spec's silences,
  not in a model's arithmetic. When two models disagree, the first question is whether the spec
  says who is right.
- *Why was the RTL right and not AT?* Neither was right until the spec said so. The pinned
  rule matches what the RTL did; I think it is the natural reading for an arbiter that samples
  requests on a clock edge, but it is a spec decision, not something the RTL proves. AT is the
  model meant to track the RTL under contention, so AT changed.
- *How do you stop the class coming back?* Regression vectors (`rtl/tests/vec/leftover.vec`), one
  shared rule for vector timing (`active_write_runs`), and a test per fix.

**What I do not know.** Whether a larger contended set or other latencies would expose another
AT vs RTL difference; the two experiment-1 runs used the default latencies.

---

## 12. What would you do next?

An honest list, in rough order:

1. Close the two open findings from the experiments: the vector platform's initial RAM content
   (X1, a contract gap QEMU exposes) and the stage 4 abort test's lost race (X3, likely needs
   `-icount shift=0` or a retry, as in bare metal).
2. Run the CI workflow; it is written but has not run.
3. Close the open spec questions in `docs/BUGS.md` (sampling of source and descriptor bytes,
   `DESC_IRQ_ALL` sampling, `PERF_CYCLES` off the cycle grid).
4. Co-simulation: run the bare-metal test against the RTL or SystemC AT through a bridge from
   QEMU, so firmware sees contention timing.
5. Driver: hardware chaining of queued transactions with `DESC` interrupts; scatter-gather;
   a device-tree binding document for `chipsim,dma-1.0`.
6. A cache and interconnect model, so cache-maintenance bugs in drivers become visible.
7. Make `wall_s` mean the same span in every runner (X2 notes), so speed comparisons need no
   correction.

---

## Glossary

| Term | Meaning here |
|---|---|
| Virtual platform | Software model of a chip or board that runs the real software stack before silicon |
| Shift-left | Starting software and verification work earlier in the schedule, on models |
| Functional model | Gets behaviour and data right; timing is approximate or reference-only (QEMU here) |
| LT / AT | TLM-2.0 loosely timed (`b_transport`, decoupling) / approximately timed (`nb_transport`, phases) |
| TLM-2.0 generic payload | Standard transaction object: command, address, data pointer, length, response |
| Temporal decoupling | An initiator runs ahead of global simulated time up to a quantum |
| Quantum | Maximum local time offset before an LT initiator must sync with the kernel |
| DMI | Direct memory interface: raw pointer into target memory, bypassing transport calls |
| PEQ | Payload event queue: delivers AT phases at their annotated times |
| qtest | QEMU's test protocol: drive MMIO, memory and the virtual clock from a test program |
| `-icount shift=0` | QEMU virtual time follows executed instructions, making runs deterministic |
| QMP | QEMU Machine Protocol: JSON control socket (stop, query, monitor commands) |
| Descriptor chain | Linked list of transfer descriptors in memory that the engine walks |
| Chunk | Our unit of copy: at most one burst, never crossing 4 KiB on either side |
| Residue | Bytes left to transfer, reported by `tx_status` |
| W1C / W1S | Write 1 to clear / write 1 to set (self-clearing) |
| RAZ/WI | Reads as zero, writes ignored |
| Set wins | A W1C does not clear a bit the hardware sets at the same instant (spec 4.4) |
| Leftover burst | A burst cut off by abort or reset that still holds the bus until its last beat (5.2) |
| Coherent mapping | DMA memory CPU and device may both access at any time (`dma_pool`, `dma_alloc_coherent`) |
| Streaming mapping | Mapping with ownership hand-offs and syncs (`dma_map_page`, `dma_sync_*`) |
| `dmaengine` / virt-dma | Linux DMA framework / its helper for software channel queues |
| AXI4 / AXI4-Lite | AMBA bus with bursts / single-transfer subset used for registers |
| INCR burst | AXI burst whose address increments each beat |
| WSTRB | AXI write byte strobes; 0 means the beat writes nothing |
| DECERR / SLVERR | AXI decode error / slave error responses |
| SVA | SystemVerilog assertions, checked during simulation |
| Round-robin | Arbitration where priority rotates past the last winner |
| EL0..EL3 | AArch64 exception levels: user, kernel, hypervisor, secure monitor |
| S-EL1 | Secure EL1 (TF-A BL2 runs there) |
| SPSR | Saved program status; M[3:0] in TF-A's print gives the EL being entered |
| VHE | Virtualization Host Extensions; Cortex-A57 lacks it, so Linux runs at EL1 with a hyp stub |
| BL1 / BL2 / BL31 / BL33 | TF-A boot ROM / trusted boot firmware / EL3 runtime / normal-world loader (U-Boot) |
| PSCI | Power State Coordination Interface: CPU on/off, system off, via SMC to BL31 |
| SMC / HVC | Calls into EL3 / EL2 |
| FIP | Firmware image package holding BL2, BL31, BL33 |
| DTB | Flattened device tree blob passed to Linux in `x0` |
| GICv3 SPI / PPI / SGI | Shared peripheral / private peripheral / software-generated interrupts |
| INTID | GIC interrupt ID; SPI n is INTID 32 + n |
| IAR / EOIR | GIC acknowledge / end-of-interrupt registers (`ICC_IAR1_EL1`, `ICC_EOIR1_EL1`) |
| Cross-check | Running every vector on every model and comparing the results |
| Vector | A `.vec` script of register, memory and time operations |
| Shrinker | Delta-debugging tool that reduces a diverging vector to a minimal repro |
| Mutation / mutant | A deliberately planted bug used to test whether the checks catch it |
| Triage bundle | Files the harness writes on failure: diagnosis, symbolized PCs, registers, traces |
| KASAN / lockdep / DMA-API debug | Kernel checkers for memory errors / lock ordering / DMA API misuse |
