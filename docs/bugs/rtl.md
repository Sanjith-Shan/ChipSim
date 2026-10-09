# RTL: bugs and spec ambiguities

Area: `rtl/` (SystemVerilog DMA, Verilator bench, `chipsim_rtl_vec`).

## Bugs found and fixed

1. **Channel next-state helpers flagged MULTIDRIVEN.** Symptom: first `verilator --lint-only
   -Wall` run reported every `*_d` signal of `csdma_channel` as written by two processes.
   Caught by: lint. Root cause: the fail/done/begin-descriptor helpers were `task`s assigning
   module-level `*_d` variables, which Verilator (correctly, per IEEE 9.2.2.2) treats as a
   second writer outside the `always_comb`. Fix: the phases now set local request flags
   (`run_end`, `run_fail`, `run_code`, `go_next`) inside the single `always_comb` and apply
   them in one place; the pre-fetch checks became a pure function `desc_check`.
2. **False combinational loop regs <-> channels (UNOPTFLAT).** Symptom: lint reported a
   circular path `busy_ev -> regs always_comb -> desc_irq_all_d -> channel always_comb ->
   busy_ev`. Caught by: lint. Root cause: one `always_comb` in `csdma_regs` computed both the
   CTRL fields (read by the channel's next-state block) and the DESC write gate (which reads
   the channel's `busy_ev`), so the two blocks depended on each other at block granularity.
   Fix: split into a CTRL decode block and a DESC decode block, and give the channel the
   registered head pointer (a START can never share an edge with a DESC write).
3. **Async reset mixed with `disable iff` (SYNCASYNCNET).** Caught by: lint. Root cause:
   flops used `posedge clk or negedge rst_n` while the SVA use `rst_n` synchronously. Fix: the
   whole block uses a synchronous active-low reset (soft reset was already synchronous).
4. **PERF_CYCLES would count a stale busy time on an immediate `DESC_ALIGN`.** Caught by:
   code review before the first simulation. Root cause: the shared fail path added
   `cyc_q + 1` whenever the running BUSY flag was set, and the START path had already set it;
   `cyc_q` still held the previous run's count (it only resets on a successful START), so a
   START with a misaligned head would have added that stale count. Fix: the START path fails
   directly and adds 0 (spec 7: the run never left the START instant); the
   `DESC_ALIGN (head)` test checks `PERF_CYCLES == 0`.
5. **Bench: round-robin reference pointer not reset by a slow soft-reset write.** Caught by:
   review. Root cause: `CsdmaSim` cleared its "this write is a soft reset" flag every cycle
   instead of on the write's handshake, so a stalled write would not reset the reference
   model's pointer. Fix: clear it on the handshake.
6. **`rtl/tests/mutants.sh` reported every mutant CAUGHT by lint, wrongly.** Symptom: first
   run said all mutants were caught at build time, and two said "sed did not apply". Caught
   by: reading the mutation output. Root cause: (a) mutants often leave a signal unused, and
   `-Wall` made Verilator fail the build, and the failed configure was reused for every later
   mutant; (b) the field separator `|` also appears in the SystemVerilog the sed expressions
   match. Fix: `-DCSDMA_VERILATOR_EXTRA=-Wno-fatal` and a fresh build tree per mutant;
   separator `@`. After the fix all 6 mutants are caught by tests or SVA.

7. **Vector runner reported every time shifted by the setup register ops.** Symptom: first
   cross-check, 25 of 29 directed vectors diverged; e.g. `s4_2_single_transfer` irq edges
   `[[840,1],[1090,0]]` vs `[[800,1],[810,0]]`, first `R` at 60 ns instead of 0. Caught by:
   cross-check (spec-py vs rtl). Root cause: `chipsim_rtl_vec` charged every register access's
   bus cycles (write 1, read 2) to reported time, even while the engine was idle and nothing
   depended on time; so `START` was accepted 6-7 cycles late, and reads while busy built a
   debt an `ADV 10` could not repay. Fix: (a) the contract's rule that ops issued while every
   channel is idle are free: the reported clock is frozen during them and the `START` accept
   edge is vector time "now"; (b) reads while busy go through a new zero-time debug read
   port (same `reg_read()` as the AXI4-Lite slave, checked against it by the new
   `debug_port_matches_bus` test); (c) an `ADV` followed by a `W` stops one cycle early so
   the write is accepted at the vector time. Result: 28 of 29 vectors clean.
8. **`P lat_rd 0x3` rejected.** Symptom: `s5_1_latency_params` failed with `line 4: bad decimal
   '0x3'`. Caught by: cross-check. Root cause: the runner parsed `P` values as decimal, but
   CONTRACT.md says numbers are `0x` hex (only `ns` values are decimal). Fix: accept `0x` hex
   and plain decimal; `tests/vec/error_and_time.vec` now uses one of each.

9. **Runner hid the drain of a leftover burst.** Symptom: SystemC owner's repro (256 B,
   BURST 4, SOFT_RESET at 700 ns, then IRQ_MASK, DESC_LO, CTRL(START) at the same instant):
   RTL done at 1570 ns, `PERF_CYCLES` 0x57; sc-at 1600 ns, 0x5a. Caught by: cross-check
   (leftover-burst profile, rtl vs sc-at). Root cause: the runner's "idle, so register ops are
   free" test looked only at channel `BUSY`; after an abort or soft reset the AXI master still
   drains its leftover burst, and those real cycles were hidden from vector time, so the
   restart looked early. Fix: idle = no channel `BUSY` and the master's new `bus_busy` output
   low (top-level `axi_busy`, observation only); while draining, ops are treated like the busy
   case. Regression: `rtl/tests/vec/leftover.vec` (done at 1600 ns, `PERF_CYCLES` 87 = the 3
   restart writes during the drain, now counted).
10. **Reported clock went backwards after a drain.** Symptom: after fix 9, the worst leftover
   case had the RTL 50 ns *earlier* than sc-at (`rand_leftover_s1_00022`: restart error irq at
   740 ns vs 790 ns). Caught by: cross-check, then a per-op trace of the runner. Root cause: a
   free op froze the reported clock at `max(vector time, last reported time)`, snapping back
   the debt; when a drain ended in the middle of a run of writes, the rest of the writes were
   "free" and the clock jumped back over cycles the drain had really used. Fix: freeze at
   `max(current reported time, vector time)`; the debt is paid back only by ADV/WAIT. (A first
   attempt set the frozen flag before reading the clock and froze at a stale value; the vector
   smoke test caught it at once.) Result: leftover profile 120/120 clean, max |dt| 40 ns, all of
   it explained by counted write cycles; directed set 29/29 clean on 4 models.

## Spec ambiguities (v1.0) and the reading the RTL takes

1. **Same-edge ordering.** A register write and an internal event (chunk completion, failure,
   decode end) can land on the same clock edge. The spec does not order them. RTL: internal
   events first, then `ABORT`, then `START` (the order 2.2 gives inside one `CH_CTRL` write).
   Consequences: an `ABORT` on the edge where the chain completes is ignored (the channel is no
   longer `BUSY`) and `DONE` stands; an `ABORT` on the edge where a non-final descriptor
   completes counts that descriptor, moves `CH_CUR_DESC` to `next`, then fails with `ABORTED`;
   a `CH_DESC_LO/HI` write on the edge where the chain ends is accepted.
2. **`IRQ_STATUS` set vs. W1C on the same edge.** Not specified. RTL: the hardware set wins.
3. **"A burst holds the bus from request to last beat" for writes.** 5.1 counts `LAT_WR`
   (address *and response*) in the write burst, so the RTL holds the bus until `BRESP`, not
   just until `WLAST`. Otherwise a write's occupancy would not be `LAT_WR + b`.
4. **Address bits above `ADDR_BITS` "are a bus error on that address" (section 3)** but the
   master bus is 40 bits wide, so such an address cannot be put on it. RTL: the burst is
   issued with the low 40 bits and `AxUSER[0] = 1`; the platform interconnect (the bench
   memory model) answers `DECERR` and writes nothing. Timing is that of a normal burst, as
   5.1 requires (`SRC_BUSERR` at the end of the read burst, etc.).
5. **Abort / soft reset of a burst already on the bus (4.3, 6).** The spec says the in-flight
   chunk "writes nothing". AXI cannot recall a burst. RTL: the channel fails (or resets) on the
   exact edge of the register write, as the spec requires; the orphaned burst runs to its end
   on the bus with `WSTRB = 0` on every write beat not yet presented, and its data and response
   are dropped. Write beats the memory already accepted before that edge (at most one chunk,
   up to 16 beats) are written by the memory. This is only visible if software reads the
   aborted descriptor's destination; 4.4 says destination bytes are guaranteed "after the
   channel leaves `BUSY`", which arguably makes it visible. Suggested spec fix: say the
   in-flight chunk's destination bytes are undefined after an abort or soft reset.
   A new `START` after such an abort waits for the orphaned burst to finish, which is a
   **timing difference vs 5.1** (fetch "begins at the instant of the START write"): up to
   `LAT_RD + 16` / `LAT_WR + 16` cycles, also in `PERF_CYCLES`. Seen in the cross-check on
   `s2_2_start_gating`: ABORT+START 26 cycles into chunk 2 (write burst in flight, 10 cycles
   to BRESP) -> completion 6830 ns vs 6730 ns, `PERF_CYCLES_LO` 672 vs 662; every other
   record identical. Not changed in the RTL: a real AXI master cannot drop a burst. Suggested
   spec fix: state that after an abort or soft reset the next fetch may wait for the bus
   master's in-flight burst to finish, and give the cross-check a tolerance for it (or make
   vectors not restart within one burst of an abort).
6. **`LAT_RD` / `LAT_WR` range.** Not given. The RTL memory model needs `>= 1` (one edge
   between an AXI address handshake and its first data/response). `chipsim_rtl_vec` rejects 0
   with exit code 2.
7. **When `BURST` is sampled.** "Sampled at each descriptor fetch": RTL samples it on the edge
   the fetch begins (START, or the completion of the previous descriptor).
8. **`ABORT` and `START` in one write while `BUSY`.** Read literally (2.2), the abort is honoured
   (raising `ERR[n]`, adding the busy time to `PERF_CYCLES`), then `START` sees `BUSY = 0` and
   restarts the channel. The RTL does exactly that.
9. **`WAIT` result field `lines` (CONTRACT.md).** Not defined whether it is all lines or the
   masked ones. `chipsim_rtl_vec` reports `irq_lines & mask`.
10. **Parameter precedence (CONTRACT.md).** Vector `P` lines vs `--param`: the command line wins.
11. **Several register writes at one vector instant while the engine is not idle.** Random
    cross-check, seed 7, 2000 vectors: 5 vectors (`rand_leftover_s7_00245`, `_00917`, `_01053`,
    `rand_single_s7_00750`, `_01561`) have the RTL 20-60 ns late. Not an RTL or runner bug: in
    each, k register writes are issued at one instant while a channel is BUSY or a leftover
    burst drains after SOFT_RESET/ABORT; each write after the first costs one real bus cycle on
    the RTL, and per CONTRACT "Time model" those cycles count (the drain progresses in them).
    Zero-time models charge nothing, so the RTL is (k-1) x 10 ns late. Minimal repro (shrunk
    from `rand_single_s7_00750`): `W 0x180 0x413` / `W 0xc 0x1` / `W 0x10 0xdc01dd27` /
    `R 0x10` / `END` -> R at 20 ns on RTL, 0 ns on spec-py. Rule for vectors: while not idle, at
    most one write per instant beyond the first op after an ADV (an ADV followed by a W is
    accepted exactly at the vector time), or an ADV past the drain window before further writes.
