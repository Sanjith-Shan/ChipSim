# Vectors, spec model and cross-check: bugs and spec ambiguities

Area: `vectors/` (compiler, executable spec model, generator, coverage) and `harness/crosscheck/`.

## Spec ambiguities found while making REGISTERS.md executable

Each entry gives the question, the reading `vectors/specmodel.py` implements, and the vectors
that depend on it. Items 1-5 were resolved by the spec clarifications of 2026-12-04 (new 4.4,
4.3/6 undefined in-flight bytes, BURST sampling point, latencies >= 1, CONTRACT WAIT `lines`
and `--param` precedence). The model and vectors follow the clarified text.

1. **Register access and internal event on the same instant: which comes first?** Resolved
   (new 4.4): event first. Also resolved: a W1C at the instant a bit is set does not clear it
   (set wins). Covered by `s4_4_same_instant`, `s4_3_abort_boundary_and_idle`.
2. **"BURST is sampled at each descriptor fetch": start or end of the fetch burst?** Resolved:
   the instant the fetch begins. Covered by `s4_1_split_4k` (BURST changed between fetches).
3. **Does a discarded in-flight chunk write nothing?** Resolved (4.3, 6): if its write burst had
   begun, its destination bytes are undefined. The model keeps old bytes and records the range;
   the compiler, generator and shrinker refuse any MR overlapping it.
4. **WAIT result `lines`: all lines or only those in the mask?** Resolved (CONTRACT): ANDed
   with the mask.
5. **`--param` vs a `P` line: which wins?** Resolved (CONTRACT): the command line.
6. **Open: `DESC_IRQ_ALL` - live value when a descriptor completes, or sampled like BURST?**
   4.2 step 7 tests it at completion; 2.2 says only BURST is sampled. Reading: live value at
   completion. `s4_2_desc_irq_all_vs_flag` part c) clears it mid-descriptor and expects no
   DESC for that descriptor. The generator never changes it mid-flight.
7. **Open: `CH_CUR_DESC_HI` when `next` has bits above ADDR_BITS.** "High 32 bits" of what:
   the 64-bit pointer as fetched, or the 40-bit bus address? Reading: the full 64-bit `next`
   value (`next = 1<<41 | x` reads HI = 0x200). `s3_addr_bits_above_40` part d) asserts it;
   the generator does not read CUR_DESC_HI in that case.
8. **Open: when are descriptor and source bytes sampled?** If software rewrites a descriptor or
   source buffer of a running chain, which value is used? Reading: the descriptor at the end of
   its fetch burst, source data at the end of each chunk's read burst. No vector depends on it.
   Suggest adding "memory the running chain reads" to 4.5.
9. **Open: PERF_CYCLES "whole number of cycles" for a START/ABORT/reset off the clock grid.**
   Vectors may ADV any number of ns. Reading: event times are relative to the START instant,
   and the busy time is floored to whole cycles. The compiler rejects ADV/WAIT values that are
   not multiples of 10 ns, so no vector depends on it.
10. **Open: set wins for a bit that was already pending and is set again at the W1C instant.**
    Reading: yes, any hardware set at that instant wins, even a re-set of a pending bit.
11. **Open: abort exactly when a chunk's read burst ends.** The write burst begins at that
    instant; with event-first (4.4) the model counts the write burst as begun, so the chunk's
    destination is undefined.
12. **Note (follows from 5.1 "no gap" + 4.4, worth stating):** an ABORT at the instant a
    non-last descriptor completes counts that descriptor and leaves `CH_CUR_DESC` on the
    *next* one, whose fetch began at that instant. Likewise DESC_ALIGN/CHAIN_LEN of the next
    descriptor are raised at the same instant as the previous descriptor's DESC bit.
13. **Open: do two concurrent channels "touch the same memory" if they only read it?**
    Reading: yes; the generator keeps every buffer of every channel disjoint.
14. **Contract: does `end.ops` count `P` and `END` lines?** Reading: every op line, both included.

## Bugs found and fixed in this area

1. **Generator: buffers that run off the end of RAM bypassed the allocator.** Symptom: none
   seen yet, found in code review. Two channels of one contended vector could both pick
   `RAM_END - n` for a partial SRC/DST_BUSERR buffer and share memory, breaking spec 4.5 and
   making the result interleaving-dependent. Fix: `Allocator.take_tail` claims the RAM tail
   once per vector and falls back to a fault-window address. Layer: review.
2. **Generator: DST_BUSERR injection dropped the readback of a whole long chain.** For chains of
   more than 16 descriptors all destinations share one buffer; injecting DST_BUSERR popped it,
   so those vectors silently stopped checking memory. Fix: only drop the descriptor's own
   buffer. Layer: review.
3. **Shrinker: numeric bisection assumed divergence is monotone in the number.** Symptom: a
   planted-bug repro kept `ADV 720` although `ADV 80` also diverges, because aborts landing in
   the second descriptor's fetch window do not show the bug. Fix: probe floor, 10, 20, 40 ...
   before bisecting. Layer: shrinker demo.
4. **Compiler crashed with a traceback on YAML syntax errors** (a `comment:` containing `: `)
   instead of reporting the file. Fix: catch `yaml.YAMLError` per file; quoted those comments.
   Layer: compiler run.
5. **Directed vector `s4_1_split_4k` filled too little source memory** (twice, after adding a
   descriptor): the expectation hash covered bytes past the MF range. Caught by
   `python -m vectors.compile --check` (spec model vs hand-derived expectations). Fix: longer MF.
6. **Test expected the planted abort bug to show in `s2_2_start_gating`.** Its ABORT+START
   restart zeroes BYTES_DONE at once, so the bug is unobservable there and the cross-check was
   right not to report it. Fix: the test's expected set. Layer: pytest.
7. **Directed vectors acknowledged interrupts at the instant they were raised.** After the
   set-wins clarification (4.4) such a W1C does nothing, so 19 vectors failed `--check`. Fix:
   every ack moved 10 ns after the WAIT, expected times re-derived. The generator now steps off
   any same-instant set before a W1C. Layer: spec model after the spec change.
8. **Directed vectors restarted inside a leftover-burst window (spec 5.2) without saying so.**
   Symptom (cross-check on the build host): `s2_2_start_gating` finished at 6830 ns on rtl vs
   6730 ns on spec-py/sc-lt/sc-at, PERF_CYCLES 672 vs 662, all data identical. Root cause: its
   ABORT+START restarts while the aborted chunk's write burst still holds the bus; contention
   models start later by design. The new classifier (`vectors/timing_class.py`) found two more
   unintended cases: `s4_3_abort_phases` c) and `s4_3_abort_boundary_and_idle` b), c), whose
   exact-instant aborts would land in a different phase on sc-at/rtl. Fix: start_gating moved
   to the `leftover` timing class (data still exact everywhere); the two abort vectors now
   restart when the cut-off burst ends. Layer: cross-check.
9. **Generator: two register writes in one time step while a channel was busy** (a BURST
   change followed by a DESC ack; also `s2_2_desc_ptr_while_busy`). On the RTL each costs a
   cycle, so the second landed two cycles late, more than the one-cycle tolerance assumes.
   Fix: at most one busy-time write per time step (generator steps 10 ns otherwise), with a
   test over directed and random vectors. Layer: review while tightening the rtl tolerance.

## Observations for other areas (not bugs in this area)

- **sc-at vs rtl disagree on leftover-burst delays.** On the 15 `leftover` vectors of
  `python -m vectors.gen --seed 1 --count 120` (results/crosscheck/v3-random), sc-at starts the
  restarted chain later than rtl: max 160 ns, mean 45 ns (report-only by design, so not a
  divergence). An older vector set without the classifier showed the same thing as 22 sc-at-only
  divergences (e.g. 2 cycles vs at most 1). Worth a look by the SystemC/RTL owners: per 5.2
  both should hold the bus exactly until the cut-off burst's last beat.
