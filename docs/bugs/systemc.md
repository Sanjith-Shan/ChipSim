# SystemC models: bugs found and fixed, spec ambiguities

Real problems hit while building `systemc/` and `scripts/build_systemc.sh`. Symptom, how it was
caught, root cause, fix.

## S1. `Bus::set_latency` crashes before the simulation starts

- **Symptom:** `lt_equals_at_random` died with SIGSEGV in `Bus::set_latency` on its first call.
- **Caught by:** CTest (unit test), backtrace with gdb.
- **Root cause:** `set_latency` invalidates DMI by calling `targ_socket[i]->invalidate_direct_mem_ptr`.
  A `multi_passthrough_target_socket` resolves its bindings only at the end of elaboration, and
  the test changed the latencies before the first `sc_start`.
- **Fix:** skip the invalidation while `sc_get_status() == SC_ELABORATION` (no DMI pointer can
  have been handed out yet).

## S2. AT burst trace reported the request time as the burst start

- **Symptom:** `at_bus_two_masters` (two AT engines on one bus) found "overlapping" bursts:
  master B's read "began" at 140 ns while A's read ran until 150 ns.
- **Caught by:** CTest (unit test).
- **Root cause:** `DmaAt` stamped a burst's start when it sent `BEGIN_REQ`. With two initiators
  a request can wait at the bus, so that is not when the burst holds the bus.
- **Fix:** the start is now the time of `END_REQ` (the bus grant). With one initiator both are
  equal, which is why the single-engine contention tests had passed.

## S3. Unit-test bugs (test code, not models)

- `abort_at_chunk_end` built a second platform after the simulation had started (SystemC error
  E529). Fixed by building both platforms first.
- `lt_equals_at_random` took the last irq edge as the completion time, but with a DESC
  interrupt already pending the line does not move at DONE. It now checks the `PERF_CYCLES`
  delta against the 5.1 formula.
- Hand-typed descriptor hex in the `.vec` files had wrong lengths (31 and 33 bytes instead of
  32), caught by a length check before the first run; the lines are now generated from
  `struct.pack`.

## S4. AT: a burst granted at the abort instant was kept as a leftover burst

- **Symptom:** random "leftover" vectors (`python3 -m vectors.gen --seed 1 --count 120 --profile
  leftover`): sc-at started work after an ABORT up to 170 ns later than the RTL. Worst case
  `rand_leftover_s1_00073`: channel 2 aborted at 2080 ns, exactly when one of its bursts ended;
  channel 3's ZERO_LEN failure came at 2340 ns in sc-at, 2170 ns in the RTL.
- **Caught by:** cross-check RTL vs sc-at (`timing_leftover_report`), then a debug trace of
  `Bus::cancel`: the withdrawn burst had been granted at 2080 ns, the abort instant.
- **Root cause:** at instant T the previous burst ends, the channel asks for its next burst
  and the bus grants it, all before the register write at T is applied (4.4). The later
  `CANCEL_REQ` found the new burst "on the bus" and let it run its full 18 cycles. In the RTL
  the abort is applied on the same edge, before the next burst is issued, and a burst that has
  not used a single cycle is not "already in flight" (5.2).
- **Fix:** `Bus::cancel` drops an active burst whose grant time is the current instant. Test
  `abort_restart_at_chunk_boundary`. Checked directly against the RTL runner with ABORT|START
  in one write at 30 ns (mid-fetch), 60, 440 (chunk boundary) and 700 ns (mid-write): identical
  completion times and PERF_CYCLES.

## S5. AT: a START at instant T lost arbitration to a request granted earlier in T

- **Symptom:** random cross-check (rand7 / rand11, 2000 vectors each): report-only
  "contended timing sc-at:rtl" max 320 / 490 ns. Shrunk: channel 0 asks for its chunk read at
  80 ns, channel 1 is started at 80 ns. RTL: ch1 irq 140 ns, ch0 260 ns, PERF_CYCLES 32.
  sc-at: ch1 200 ns, ch0 260 ns, PERF_CYCLES 38.
- **Caught by:** the random cross-check (shrunk repro from the coordinator).
- **Root cause:** the arbiter waits for the instant to settle, but the testbench applies a
  register write at T only after the hardware's own activity at T (4.4). So channel 0 was
  granted at 80 ns before channel 1's START existed. 5.2 (now pinned) says every request of a
  cycle competes, including the first fetch of a START accepted in that cycle; the pointer
  was 1, so channel 1 should have won.
- **Fix:** `DmaAt::preempt_same_instant_grant`. A request that arrives at the instant of an
  existing grant, and has priority under the pointer that grant was made with, takes the
  grant back (the burst is withdrawn; it has not used a bus cycle) and arbitration runs
  again. Tests `same_instant_start_competes` (both styles) and `vec_at.same_instant_start`.

## Spec ambiguities (interpretations chosen)

- **A1. Bus occupancy of an aborted burst (5.2 vs 4.3). Resolved by the spec** (5.2 "Leftover
  bursts"). First interpretation: AT withdrew the burst at the abort instant, so `ABORT|START`
  restarted with reference timing. The cross-check showed the RTL keeps the bus until the
  burst's last beat (`vectors/directed/s2_2_start_gating.yaml`: RTL done at 6830 ns, AT then
  6730 ns), and the spec now says so. AT changed: a withdrawn burst that is already on the bus
  stays there until its last beat (no data, no response); the next request queues behind it.
  Now RTL and sc-at agree on that vector (6830 ns).
- **A2. Arbitration among requests at the same instant (5.2). Resolved by the spec** (5.2 now
  pins the pointer rule and same-cycle competition; see S5). Original note: "Round-robin" does not say which
  requests count at instant t. The AT arbiter decides once all activity at t has settled, so a
  channel whose decode or previous burst ends at t competes with channels already waiting; the
  pointer gives priority to the channel after the last one granted. The RTL may sample requests
  differently (for example one cycle later); the cross-check should allow for it.
- **A3. In-flight chunk after ABORT/SOFT_RESET.** Since the 4.3 clarification the bytes are
  undefined once the write burst has begun. Both SystemC models keep the stricter "writes
  nothing" (LT by restoring a pre-image, AT by cancelling the burst before its data moves).
- **A4. Register accesses carrying an annotated delay.** The spec has no notion of it. The
  register target applies every access at the current simulated time and ignores the delay; a
  temporally decoupled initiator must synchronise before touching the block.
- **A5. Zero-time effects of a write (4.4).** A START whose head is misaligned fails at the
  instant of the write; a read in the same instant sees `ERROR`. Likewise an IRQ_MASK write
  raises the line at that instant. Treated as internal events at T, visible to the next access
  at T.
- **A6. Remaining RTL vs sc-at leftover differences: an RTL runner time-model artefact, not
  an sc-at bug.** After S4 the random leftover set still shows sc-at later than the RTL by up to
  160 ns (97 of 120 vectors, never the other way round). In every one, register ops sit
  between the ABORT / SOFT_RESET and the restart while no channel is BUSY. `rtl/README.md`
  ("Register access in vectors") runs those ops as real bus cycles that are free in vector
  time, so the orphaned burst drains during cycles the vector never sees. No vector where
  ABORT and START are in one write diverges. Minimal reproduction (256 bytes, BURST 4,
  SOFT_RESET at 700 ns then IRQ_MASK, DESC_LO and CTRL writes in the same instant): RTL done
  at 1570 ns with PERF_CYCLES 0x57, sc-at 1600 ns with 0x5a. The difference is exactly the 3
  hidden write cycles. By CONTRACT.md "Time model" (register ops take zero vector time; a
  runner that needs cycles must deduct them and report its times truthfully), sc-at is
  right. The RTL runner should count those cycles while the bus is busy (or the harness should
  allow for them). Not changed in `rtl/`.
- Resolved by the coordinator during the work (now in REGISTERS.md / CONTRACT.md): same-instant
  ordering and set-wins W1C, BURST sampling point, LAT >= 1, WAIT `lines` masked, `--param`
  overriding `P`.
