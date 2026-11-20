# QEMU model: bugs and spec notes

Area: `qemu/` (device model `chipsim-dma`, qtest suite, `run_vec.py`) and `scripts/build_qemu.sh`.

## Bugs

### Q1. Trace event format string out of order with its arguments
- **Symptom:** first build failed in the generated `trace-hw_dma.c`: `format '%ld' expects
  long int, but argument 4 has type uint32_t`.
- **Caught by:** compiler (`-Werror=format`), first build.
- **Root cause:** in `hw/dma/trace-events`, `chipsim_dma_chunks(ch, count, bytes_done, t)`
  printed `t` before `bytes_done`.
- **Fix:** format string reordered to follow the argument list (patch 0001).

### Q2. `build_qemu.sh` configure step aborted on `--disable-download`
- **Symptom:** `configure` stopped with "missing subprojects".
- **Caught by:** first run of `scripts/build_qemu.sh`.
- **Root cause:** QEMU 11 needs its meson subprojects (keycodemapdb, berkeley-softfloat, ...)
  fetched at configure time; a fresh shallow clone does not have them.
- **Fix:** dropped `--disable-download`; meson fetches the pinned subproject revisions from
  QEMU's own wrap files.

### Q3. QEMU aborted at startup: duplicate property `chipsim-dma` on the machine
- **Symptom:** every qtest died with `attempt to add duplicate property 'chipsim-dma' to
  object (type 'virt-11.1-machine')`.
- **Caught by:** qtest, first run (and by other agents using the installed binary).
- **Root cause:** the device was added as QOM child `chipsim-dma` of the machine, but the
  machine's on/off property already had that name (child links are properties too).
- **Fix:** the child is `/machine/chipsim-dma0`; qtest and `run_vec.py` use that path.
- **Why others saw it more than once:** the binary installed from the first full build
  carried this bug and stayed in `$CHIPSIM_WORK/out/qemu` until the fixed build was
  installed; nothing re-validated it on install. `build_qemu.sh` now also takes a lock so two
  concurrent runs cannot reset and re-patch the tree under a running ninja.

### Q4. Tests and vectors acknowledged interrupts at the instant they were set
- **Symptom:** after the 4.4 "set wins over clear" clarification, `/aarch64/chipsim-dma/chain`
  failed (`irq(&d, 0)` should be FALSE), and `migration` the same way; in
  `chain_desc_irq.vec` the second `WAIT` returned at once on the un-cleared DESC bit.
- **Caught by:** qtest (harness run); vector run.
- **Root cause:** the tests stepped the clock to exactly the event time and W1C'd the bit at
  that instant. Under 4.4 the device (correctly) keeps the bit.
- **Fix:** every ack now happens at least 10 ns after the set instant (`ADV 10` in the
  vectors); `/aarch64/chipsim-dma/same-instant` tests set-wins directly.

### Q5. Vector runner: RAM not zero at start (the `virt` device tree at 0x4000_0000)
- **Symptom:** 2 of 2500 random vectors diverged on qemu only, memory only: `MR` of bytes no
  op had written returned DTB contents (`d00dfeed...`, `virtio,mm...`) instead of zeros
  (`docs/bugs/experiments.md` X1).
- **Caught by:** the random cross-check (experiment 1, seed 2027).
- **Root cause:** `virt` writes its generated device tree at the RAM base even under
  `-accel qtest` with no kernel; `run_vec.py` did not clear it. CONTRACT.md now requires zeroed RAM.
- **Fix:** before the first op, `run_vec.py` memsets the first 2 MiB of RAM (the DTB buffer is
  at most 1 MiB, `FDT_MAX_SIZE`) with one qtest command. `run_vec.py --check-ram` verifies all
  128 MiB read zero (passes); `qemu/tests/ram_zero.vec` checks it on every run. Both X1
  vectors now agree with spec-py (`harness.crosscheck --models spec-py,qemu`: 2 clean).

## Spec ambiguities (REGISTERS.md 1.0 / CONTRACT.md) and the reading the QEMU model takes

1. **When is `BURST` sampled?** (Resolved by the coordinator's 1.0 clarification: at the
   instant the fetch begins, which is what the model does.)
2. **`PERF_CYCLES` after an abort between clock edges.** Spec 7 adds "the whole number of
   cycles since START". An `ABORT` write can land at a time that is not a whole number of
   cycles after `START` (any ns in qtest). The model adds `floor((t - t_start) / 10 ns)`.
3. **Memory modified by the CPU while a descriptor is in flight.** 4.5 makes destination
   bytes undefined until completion, but says nothing about the CPU rewriting the *source*
   range (or a not-yet-fetched descriptor) of a running chain. The lazy QEMU model reads a
   chunk's source when it catches up, which can be later in host time than the chunk's
   simulated read. The model assumes software does not modify the source of a running
   descriptor (a model may then read either value); 4.5 does not say so explicitly. (Descriptors are always read at their fetch instant, because the
   timer wakes the model at the end of every fetch.)
4. **`WAIT` record `lines` field** (CONTRACT.md). (Resolved in CONTRACT.md: high lines
   ANDed with the mask; the runner does that.)
5. **`end` record `ops` count** (CONTRACT.md). Not said whether `END` itself counts. The QEMU
   runner counts every op executed including `END`. Likewise `P` lines are counted as ops
   for the op index `i` (CONTRACT.md lists `P` among the ops).
6. **Fault-injection rate units.** Spec 9 says "a seeded probability" without units. The
   model takes `fault-rate` as a percentage (0..100) per access of the chosen kind, with one
   PRNG stream per channel so the result does not depend on channel interleaving.
