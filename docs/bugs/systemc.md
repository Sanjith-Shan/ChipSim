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

## Spec ambiguities (interpretations chosen)

- **A1. Bus occupancy of an aborted burst (5.2 vs 4.3). Resolved by the spec** (5.2 "Leftover
  bursts"). First interpretation: AT withdrew the burst at the abort instant, so `ABORT|START`
  restarted with reference timing. The cross-check showed the RTL keeps the bus until the
  burst's last beat (`vectors/directed/s2_2_start_gating.yaml`: RTL done at 6830 ns, AT then
  6730 ns), and the spec now says so. AT changed: a withdrawn burst that is already on the bus
  stays there until its last beat (no data, no response); the next request queues behind it.
  Now RTL and sc-at agree on that vector (6830 ns).
- **A2. Arbitration among requests at the same instant (5.2).** "Round-robin" does not say which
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
- Resolved by the coordinator during the work (now in REGISTERS.md / CONTRACT.md): same-instant
  ordering and set-wins W1C, BURST sampling point, LAT >= 1, WAIT `lines` masked, `--param`
  overriding `P`.
