# Bug log

Every real bug hit while building ChipSim, merged from the per-area logs in `docs/bugs/*.md`
(which stay as the originals). Each entry: symptom, the layer that caught it, root cause, fix.
Nothing here is invented; where an original is vague, so is the entry.

IDs: the originals' IDs are kept. Where an original only numbered its items, the area prefix is
added: `RTL-n` (`docs/bugs/rtl.md`, "Bugs found and fixed" item n), `V-n`
(`docs/bugs/vectors.md`, "Bugs found and fixed" item n). `SPEC-n` collects the spec
ambiguities that changed the spec or are still open and seen in the cross-check; the
originals they come from are named in each entry.

Classes:
- **model bug**: one of the five models (spec-py, QEMU, SystemC LT/AT, RTL) or the platform
  wiring did the wrong thing.
- **runner or tooling bug**: a vector runner, test, testbench, harness or test script was wrong;
  the model was right.
- **spec ambiguity**: the spec text allowed two readings, or said something no bus can do.
- **generator bug**: the vector generator, or a hand-written vector, broke a vector rule.
- **build or environment**: build scripts, toolchains, host or QEMU machine options.

## Summary

| ID | Area | Symptom | Caught by | Class |
|---|---|---|---|---|
| Q1 | qemu | Trace format string out of order, build fails | build (compiler) | model bug |
| Q2 | qemu | `configure` aborts on `--disable-download` | build (script) | build or environment |
| S1 | systemc | SIGSEGV in `Bus::set_latency` before `sc_start` | unit test | model bug |
| S2 | systemc | AT burst trace shows overlapping bursts | unit test | model bug |
| S3 | systemc | Three unit-test mistakes (E529, wrong completion time, bad descriptor hex) | unit test | runner or tooling bug |
| S4 | systemc | AT keeps a burst granted at the abort instant as a leftover | cross-check | model bug |
| S5 | systemc | AT: a START at instant T lost arbitration to a grant made earlier in T | cross-check | model bug |
| RTL-1 | rtl | MULTIDRIVEN on every `*_d` signal | lint | model bug |
| RTL-2 | rtl | False combinational loop regs <-> channels | lint | model bug |
| RTL-3 | rtl | Async reset mixed with `disable iff` | lint | model bug |
| RTL-4 | rtl | Stale `PERF_CYCLES` on an immediate `DESC_ALIGN` | review | model bug |
| RTL-5 | rtl | Bench round-robin reference not reset by a slow soft-reset write | review | runner or tooling bug |
| RTL-6 | rtl | Mutation script reported every mutant caught by lint | review | runner or tooling bug |
| RTL-7 | rtl | Runner shifted every time by setup register ops (25 of 29 vectors diverged) | cross-check | runner or tooling bug |
| RTL-8 | rtl | Runner rejected `P lat_rd 0x3` | cross-check | runner or tooling bug |
| RTL-9 | rtl | Runner hid the drain of a leftover burst | cross-check | runner or tooling bug |
| RTL-10 | rtl | Runner's reported clock went backwards after a drain | cross-check | runner or tooling bug |
| V-1 | vectors | Generator could give two channels the same RAM-tail buffer | review | generator bug |
| V-2 | vectors | DST_BUSERR injection dropped a whole chain's readback | review | generator bug |
| V-3 | vectors | Shrinker assumed divergence is monotone in a number | tool demo | runner or tooling bug |
| V-4 | vectors | Compiler traceback on YAML syntax errors | tool run | runner or tooling bug |
| V-5 | vectors | `s4_1_split_4k` filled too little source memory | spec-model check | generator bug |
| V-6 | vectors | Test expected an unobservable planted bug | unit test | runner or tooling bug |
| V-7 | vectors | 19 directed vectors acknowledged at the set instant | spec-model check | generator bug |
| V-8 | vectors | Directed vectors restarted inside a leftover-burst window | cross-check | generator bug |
| V-9 | vectors | Generator issued two busy-time writes in one step | review | generator bug |
| V-10 | vectors | One-write rule ignored the leftover drain (5 of 2000 vectors) | cross-check | generator bug |
| V-11 | vectors | Contended vectors started channels with several writes at one instant | cross-check | generator bug |
| V-12 | vectors | Spec model treated copies of undefined bytes as defined | cross-check | model bug |
| H1 | harness | Every host stage died with `TypeError` | harness self-check | runner or tooling bug |
| H2 | harness | Smoke stage "passed" zero qtests | harness self-check | runner or tooling bug |
| H3 | harness | Triage symbolized a BL31 PC inside `bl1.elf` | review | runner or tooling bug |
| Q3 / H4 / BM1 | qemu, harness, baremetal | QEMU aborts: duplicate property `chipsim-dma` | qtest (then smoke stage, bare metal) | model bug |
| H5 | harness | Triage lost the exception level on QEMU 11 | review | runner or tooling bug |
| H6 | harness | Bare-metal stage 6/32 failures without `-icount` | ladder (baremetal) | runner or tooling bug |
| Q4 / H7 | qemu, harness | qtests and a vector acknowledged at the set instant | qtest (ladder `qtest` stage) | runner or tooling bug |
| H8 | harness | Killed harness left an orphaned QEMU and console driver | review | runner or tooling bug |
| B1 | boot | Buildroot refuses a `PATH` with spaces (WSL) | build (script) | build or environment |
| B2 | boot | TF-A build missing `libfdt` (submodules) | build (script) | build or environment |
| B3 | boot | U-Boot and Linux ran at EL1 instead of EL2 | review (boot log) | build or environment |
| BM2 | baremetal | `error_codes` compared 64 bytes that were never written | bare metal | runner or tooling bug |
| BM3 | baremetal | `abort` and `soft_reset` lost their race on a loaded host | bare metal | runner or tooling bug |
| D1 | driver | Console driver never saw a command finish (`\r\r\n`) | dmatest runner | runner or tooling bug |
| D2 | driver | Guest helper reported the `module` link as a device | dmatest runner | runner or tooling bug |
| D3 | driver | Fault-injection run: transfers "lost" on a shared channel | dmatest runner | runner or tooling bug |
| D4 | driver | Fault-injection run: dmatest summary lines missing | dmatest runner | runner or tooling bug |
| D5 | driver | Debug run failed on the DMA-API debug banner | dmatest runner | runner or tooling bug |
| D6 | driver | Kernel version in `summary.json` truncated to `6.` | review | runner or tooling bug |
| P1 | portability | `sc_time(cyc(n), SC_NS)` ambiguous on macOS | build (compiler) | build or environment |
| P2 | portability | Verilator FST writer cannot find `lz4.h` on macOS | build (script) | build or environment |
| SPEC-1 | spec | Byte order of the `ID` string unstated | writing the spec as code | spec ambiguity |
| SPEC-2 | spec | Unnamed register bits unspecified | writing the spec as code | spec ambiguity |
| SPEC-3 | spec | High-address-bit rule cannot apply to the head pointer | writing the spec as code | spec ambiguity |
| SPEC-4 | spec | Same-instant ordering; W1C vs hardware set | writing the spec as code | spec ambiguity |
| SPEC-5 | spec | "Abort writes nothing" is impossible on a real bus | writing the spec as code | spec ambiguity |
| SPEC-6 | spec | When `BURST` is sampled | writing the spec as code | spec ambiguity |
| SPEC-7 | spec | Range of `LAT_RD`/`LAT_WR` | writing the spec as code | spec ambiguity |
| SPEC-8 | spec | Leftover burst after abort delays the next bus user | cross-check | spec ambiguity |
| SPEC-9 | spec | Round-robin pointer and same-cycle requests unspecified | cross-check | spec ambiguity |
| X1 / Q5 | experiments, qemu, contract | QEMU's vector RAM started with the device tree, not zeros | cross-check (experiment 1) | runner or tooling bug |
| X3 / D7 | experiments, driver | Stage 4 abort test missed its copy once in 20 ladder runs | ladder (`linux` stage) | runner or tooling bug |
| X4 | experiments, harness | Bare-metal stage failed a passing run: "boot banners missing: verdict" | ladder (`baremetal` stage) | runner or tooling bug |

"Writing the spec as code" means the question came up while turning REGISTERS.md into the YAML
register map, the RTL or the spec model, before any test ran.

### Counts

Computed from the 62 rows above.

| Class | Count |
|---|---|
| runner or tooling bug | 28 |
| model bug | 11 |
| spec ambiguity | 9 |
| generator bug | 8 |
| build or environment | 6 |
| **total** | **62** |

| Caught by | Count | Rows |
|---|---|---|
| cross-check | 13 | S4, S5, RTL-7..10, V-8, V-10, V-11, V-12, SPEC-8, SPEC-9, X1/Q5 |
| review (code review, reading logs or output) | 11 | RTL-4..6, V-1, V-2, V-9, H3, H5, H8, B3, D6 |
| writing the spec as code | 7 | SPEC-1..7 |
| build (compiler or build script) | 6 | Q1, Q2, B1, B2, P1, P2 |
| unit test or spec-model check | 6 | S1, S2, S3, V-5, V-6, V-7 |
| dmatest runner checks | 5 | D1..D5 |
| lint (Verilator `-Wall`) | 3 | RTL-1..3 |
| QEMU qtest or a ladder stage | 5 | Q3/H4/BM1, Q4/H7, H6, X3/D7, X4 |
| bare-metal test run directly | 2 | BM2, BM3 |
| harness self-check | 2 | H1, H2 |
| tool run or demo | 2 | V-3, V-4 |

RESULTS.md counts 12 problems found by the cross-check; this log has 13 cross-check rows because it
keeps SPEC-9 (the spec's silence) and S5 (the AT fix) as separate rows for one root cause. A run
of 20 consecutive ladders on the final tree passed 20/20; the two earlier series of 20 failed
once each, on X3/D7 and X4.

Two things stand out. The cross-check caught most of the subtle problems, and more than half of
those (8 of 13) were in the runners or the vectors, not in a model: a cross-check is only as good as the
time model every runner shares. And most model bugs (8 of 11) were caught before any cross-model
run, by the compiler, lint, unit tests, qtest or review.

## Spec changes these forced

Each maps to a line of the changelog at the end of `docs/REGISTERS.md`.

| Changelog line | Change | From |
|---|---|---|
| 1.0, clarifications only (found while writing the machine-readable register map) | Byte order of `ID` ("C" is bits [31:24]); every unnamed bit is RAZ/WI; the high-address-bit rule cannot apply to the head pointer | SPEC-1, SPEC-2, SPEC-3 |
| 1.0, clarifications (found while writing the RTL) | New 4.4: internal events before register access at the same instant, set wins over W1C; in-flight chunk destination undefined after abort or reset (was "writes nothing"); `BURST` sampled when the fetch begins; `LAT_RD`/`LAT_WR` >= 1 | SPEC-4, SPEC-5, SPEC-6, SPEC-7 |
| 1.0, clarification (found by the cross-check on `s2_2_start_gating`) | 5.2 "Leftover bursts": a burst cut off by abort or reset holds the bus until its last beat | SPEC-8 |
| 1.0, clarification (found by the random cross-check, sc-at vs RTL on contended vectors) | 5.2: the round-robin pointer rule (after a grant to `g` it moves to `(g + 1) mod 4`) and that all requests raised in one cycle compete together, including the first fetch of a START accepted in that cycle | SPEC-9, S5 |

The build contract (`docs/CONTRACT.md`) changed too: `WAIT` `lines` is ANDed with the mask,
`--param` overrides a `P` line, register ops while the engine is idle are free in vector time
(from RTL-7), and a draining leftover burst is not idle (from RTL-9).

---

## Spec and register map

### SPEC-1. Byte order of the `ID` string
- **From:** `docs/bugs/regmap.md` ambiguity 1.
- **Symptom:** `ID` = 0x43534D44 is "CSMD" read most significant byte first, but "DMSC" in
  little-endian memory order. The spec did not say which.
- **Caught by:** writing `spec/chipsim_dma.yaml` and checking the seeded header by hand.
- **Resolution:** REGISTERS.md 2.1 now says "most significant byte first ('C' is bits [31:24])".

### SPEC-2. Unnamed bits
- **From:** `docs/bugs/regmap.md` ambiguity 3.
- **Symptom:** nothing was said about unused bits of `CAPS` ([7:4]) and `CH_STATUS` ([7:3],
  [31:12]).
- **Resolution:** spec section 2: every bit of a listed register that is not part of a named field
  is RAZ/WI. The YAML already treated it that way.

### SPEC-3. High-address-bit rule and the head pointer
- **From:** `docs/bugs/regmap.md` ambiguity 2.
- **Symptom:** section 3 said high address bits in "the head pointer" are a bus error, but
  `CH_DESC_HI` bits [31:8] are RAZ/WI, so the head pointer can never have them.
- **Resolution:** section 3 now says the head pointer cannot have such bits.

No bug was logged for the generator itself: `check-docs` and the golden-header test
(`tools/regmap/tests/test_golden_header.py`, 89 macros) found no disagreement between
REGISTERS.md 1.0 and the seeded header.

### SPEC-4. Same-instant ordering and set-wins W1C
- **From:** `docs/bugs/rtl.md` ambiguities 1 and 2, `docs/bugs/vectors.md` item 1.
- **Symptom:** a register write and an internal event (chunk completion, failure) can land on
  the same clock edge; the spec did not order them, nor say whether a W1C clears a bit set on
  that same edge.
- **Caught by:** writing the RTL and the spec model.
- **Resolution:** new 4.4. The internal event is applied first; a W1C does not clear a bit the
  hardware set at that instant. The RTL implements it as
  `irq_status_q <= (irq_status_q & ~irq_clr) | irq_set` (`rtl/src/csdma_regs.sv`).
- **Knock-on:** V-7 (19 directed vectors) and Q4/H7 (qtests and a vector) acknowledged at the set instant.

### SPEC-5. An abort cannot recall a burst
- **From:** `docs/bugs/rtl.md` ambiguity 5, `docs/bugs/vectors.md` item 3.
- **Symptom:** the spec said the in-flight chunk "writes nothing" after an abort or soft reset.
  AXI has no way to cancel a burst. Write beats the memory already accepted are written.
- **Caught by:** writing the RTL AXI master.
- **Resolution:** 4.3 and 6: if the write burst had begun, each destination byte of that chunk
  holds either its old or its new value. The RTL drains the orphaned burst with `WSTRB = 0` on
  the beats not yet presented and drops its response. Both SystemC models keep the stricter
  "writes nothing" (LT restores a pre-image, AT cancels before data moves), which the spec
  allows. The spec model records the undefined range, and the compiler, generator and shrinker
  refuse any `MR` over it.

### SPEC-6. When `BURST` is sampled
- **From:** `docs/bugs/qemu.md` ambiguity 1, `docs/bugs/rtl.md` ambiguity 7,
  `docs/bugs/vectors.md` item 2.
- **Resolution:** at the instant the descriptor's fetch begins (2.2). Covered by
  `s4_1_split_4k`.

### SPEC-7. Range of `LAT_RD` / `LAT_WR`
- **From:** `docs/bugs/rtl.md` ambiguity 6.
- **Symptom:** no range given; the RTL memory model needs one edge between an AXI address
  handshake and its first data or response.
- **Resolution:** both must be at least 1 (5). Runners reject 0 with exit code 2.

### SPEC-8. A leftover burst after abort or reset delays the next bus user
- **From:** `docs/bugs/rtl.md` ambiguity 5, `docs/bugs/systemc.md` A1, `docs/bugs/vectors.md`
  item 8.
- **Symptom:** on `s2_2_start_gating` (ABORT+START 26 cycles into a chunk, during its write
  burst) the RTL finished at 6830 ns, spec-py/QEMU/LT/AT at 6730 ns; `PERF_CYCLES_LO` 672 vs 662.
  Every data record was identical.
- **Caught by:** cross-check, RTL vs the reference-timing models.
- **Root cause:** the restart's first fetch waits for the cut-off write burst to finish on the
  bus. The spec said the fetch "begins at the instant of the START write".
- **Resolution:** new 5.2 "Leftover bursts": the burst holds the bus until its last beat (at
  most `max(LAT_RD, LAT_WR) + 16` cycles); only models that model contention show it. AT was
  changed to keep a withdrawn on-bus burst until its last beat (then also 6830 ns). The vector
  tools got a `leftover` timing class (V-8).

### SPEC-9. Round-robin pointer and same-cycle requests
- **From:** `docs/bugs/vectors.md` "Observations", `docs/bugs/systemc.md` A2 and S5.
- **Symptom:** after V-11 removed the multi-write effect, 47 of 500 seed-7 contended vectors
  still differed by more than 50 ns between sc-at and rtl (report-only). They shrank to one
  12-line vector: channel 0's first chunk read and channel 1's first fetch (its START written at
  80 ns) want the bus in the same cycle. RTL granted channel 1 first (ch1 irq 140 ns, ch0 260 ns,
  `PERF_CYCLES` 32); sc-at granted channel 0 (ch1 200 ns, `PERF_CYCLES` 38).
- **Caught by:** cross-check, contended timing report.
- **Root cause:** 5.2 said only "round-robin, starting from channel 0 after reset". It did not
  say where the pointer moves or how a request raised on the grant cycle is ordered.
- **Resolution:** 5.2 now says the pointer moves to `(g + 1) mod 4` after a grant to `g`, and all
  requests raised in one cycle compete together, including the first fetch of a START accepted
  in that cycle. That is what the RTL did; sc-at was fixed (S5).

### Other open spec questions (not counted above)

Logged with the reading each model takes; no vector depends on them unless stated.

- `DESC_IRQ_ALL` live at completion or sampled like `BURST` (vectors 6; reading: live).
- `CH_CUR_DESC_HI` when `next` has bits above 40 (vectors 7; reading: the full 64-bit value).
- When descriptor and source bytes are sampled if software rewrites them mid-chain (vectors 8,
  qemu 3; suggestion: add "memory the running chain reads" to 4.5).
- `PERF_CYCLES` for a START/ABORT off the 10 ns grid (vectors 9, qemu 2; reading: floor).
- Set wins for a bit already pending and set again (vectors 10; reading: yes).
- Abort exactly when a read burst ends (vectors 11; reading: the write burst has begun).
- Whether read-only sharing counts as "touching the same memory" (vectors 13; reading: yes).
- `end.ops` counting `P` and `END` (vectors 14, qemu 5; reading: both counted).
- Fault-injection rate units (qemu 6; reading: percent per access).
- Write-burst occupancy until `BRESP` (rtl 3), address bits above 40 as `AxUSER[0]` + `DECERR`
  (rtl 4), register accesses with an annotated TLM delay (systemc A4), zero-time effects of a
  write (systemc A5).

---

## QEMU model

### Q1. Trace event format string out of order with its arguments
- **Symptom:** first build failed in generated `trace-hw_dma.c`: `format '%ld' expects long int,
  but argument 4 has type uint32_t`.
- **Caught by:** compiler (`-Werror=format`), first build.
- **Root cause:** in `hw/dma/trace-events`, `chipsim_dma_chunks(ch, count, bytes_done, t)` printed
  `t` before `bytes_done`.
- **Fix:** format string reordered (patch 0001).

### Q2. `build_qemu.sh` configure aborted on `--disable-download`
- **Symptom:** `configure` stopped with "missing subprojects".
- **Caught by:** first run of `scripts/build_qemu.sh`.
- **Root cause:** QEMU 11 fetches its meson subprojects at configure time; a fresh shallow clone
  does not have them.
- **Fix:** dropped `--disable-download`; meson fetches the pinned revisions from QEMU's wrap files.

### Q3 / H4 / BM1. QEMU aborts at machine creation: duplicate property `chipsim-dma`
- **Symptom:** every qtest and guest run died at once: `attempt to add duplicate property
  'chipsim-dma' to object (type 'virt-11.1-machine')`.
- **Caught by:** qtest, first run (Q3); later by ladder stage `smoke` (`qtest aborted after 0
  ok`, H4) and the first bare-metal run (BM1), which were still using the old installed binary.
- **Root cause:** patch 0002 added the device as a QOM child named `chipsim-dma`, the same name
  as the machine's on/off property; child links are properties too. The patch was fixed to
  `chipsim-dma0`, but the binary installed from the first build stayed in `$CHIPSIM_WORK/out/qemu`
  and nothing re-validated it.
- **Fix:** child `/machine/chipsim-dma0`; a rebuild (`python -m harness build qemu`; the content
  hash of `qemu/patches` no longer matched the stamp, which is the case input-hash staleness
  exists for). `build_qemu.sh` also takes a lock so two concurrent runs cannot re-patch the tree
  under a running ninja.

### Q4 / H7. Tests and vectors acknowledged interrupts at the instant they were set
- **Symptom:** after the set-wins clarification (SPEC-4), `/aarch64/chipsim-dma/chain` failed
  (`'irq(&d, 0)' should be FALSE`) and aborted the qtest binary after 3 tests, so 15 never ran;
  `migration` failed the same way; in `qemu/tests/chain_desc_irq.vec` the second `WAIT` returned
  at once on the un-cleared `DESC` bit.
- **Caught by:** qtest (ladder stage `qtest`, H7) and a vector run.
- **Root cause:** the tests stepped to exactly the event time and wrote the W1C at that instant.
  Under 4.4 the device correctly keeps the bit.
- **Fix:** every ack happens at least 10 ns after the set instant; a new qtest
  `/aarch64/chipsim-dma/same-instant` tests set-wins directly. `harness run qtest` passes 18/18.
- **Effect while it was open:** `inject` treated `qtest` as failing on the baseline (tolerated),
  so planted bugs were credited to the next stage that caught them.

---

## SystemC models

### S1. `Bus::set_latency` crashes before the simulation starts
- **Symptom:** `lt_equals_at_random` died with SIGSEGV in `Bus::set_latency`.
- **Caught by:** CTest, backtrace in gdb.
- **Root cause:** `set_latency` invalidates DMI through `targ_socket[i]->invalidate_direct_mem_ptr`.
  A `multi_passthrough_target_socket` resolves its bindings only at the end of elaboration, and
  the test changed latencies before the first `sc_start`.
- **Fix:** skip the invalidation during `SC_ELABORATION`; no DMI pointer can exist yet.

### S2. AT burst trace reported the request time as the burst start
- **Symptom:** `at_bus_two_masters` saw "overlapping" bursts: B's read "began" at 140 ns while A's
  ran until 150 ns.
- **Caught by:** CTest.
- **Root cause:** `DmaAt` stamped the start at `BEGIN_REQ`; with two initiators a request can wait
  at the bus.
- **Fix:** the start is `END_REQ` (the grant). With one initiator both are equal, which is why the
  single-engine tests had passed.

### S3. Unit-test bugs (test code, not models)
- `abort_at_chunk_end` built a second platform after simulation start (SystemC E529). Fixed by
  building both first.
- `lt_equals_at_random` took the last irq edge as completion time, but with `DESC` already pending
  the line does not move at `DONE`. Now checks the `PERF_CYCLES` delta against the 5.1 formula.
- Hand-typed descriptor hex had 31 and 33 bytes; caught by a length check, now generated with
  `struct.pack`.

### S4. AT kept a burst granted at the abort instant as a leftover
- **Symptom:** random `leftover` vectors: sc-at restarted up to 170 ns later than the RTL. Worst,
  `rand_leftover_s1_00073`: channel 3's `ZERO_LEN` at 2340 ns on sc-at, 2170 ns on RTL.
- **Caught by:** cross-check (rtl vs sc-at, `timing_leftover_report`), then a trace of `Bus::cancel`.
- **Root cause:** at instant T the previous burst ends, the channel requests its next burst and
  the bus grants it, all before the register write at T is applied (4.4). `CANCEL_REQ` then found
  a burst "on the bus" and let it run 18 cycles. In the RTL the abort applies on the same edge,
  before the next burst issues; a burst that has not used one cycle is not in flight.
- **Fix:** `Bus::cancel` drops an active burst whose grant time is the current instant. Test
  `abort_restart_at_chunk_boundary`; checked against the RTL runner at 30, 60, 440 and 700 ns.

### S5. AT: a START at instant T lost arbitration to a request granted earlier in T
- **Symptom:** random cross-check (seeds 7 and 11, 2000 vectors each): contended sc-at vs rtl
  timing report max 320 / 490 ns. Shrunk repro as in SPEC-9.
- **Caught by:** the random cross-check (repro shrunk by the coordinator).
- **Root cause:** the AT arbiter waits for the instant to settle, but the testbench applies a
  register write at T only after the hardware's own activity at T (4.4). So channel 0 was granted
  at 80 ns before channel 1's START existed. With the pointer at 1, channel 1 should have won.
- **Fix:** `DmaAt::preempt_same_instant_grant`: a request that arrives at the instant of an
  existing grant, and has priority under the pointer that grant was made with, takes the grant
  back (the burst has not used a bus cycle) and arbitration runs again. Tests
  `same_instant_start_competes` and `vec_at.same_instant_start`. Afterwards the contended sc-at vs rtl
  report is 0 ns max on both experiment-1 runs (RESULTS.md section 1: 54872 and 215550 timed
  records).

---

## RTL

### RTL-1. Next-state helpers flagged MULTIDRIVEN
- **Caught by:** `verilator --lint-only -Wall`.
- **Root cause:** helper `task`s assigned module-level `*_d` variables, a second writer outside the
  `always_comb`.
- **Fix:** local request flags set inside the single `always_comb`, applied in one place;
  pre-fetch checks became the pure function `desc_check`.

### RTL-2. False combinational loop regs <-> channels (UNOPTFLAT)
- **Caught by:** lint.
- **Root cause:** one `always_comb` in `csdma_regs` computed both the CTRL fields the channel reads
  and the DESC write gate that reads the channel's `busy_ev`.
- **Fix:** split into a CTRL decode block and a DESC decode block; the channel gets the registered
  head pointer.

### RTL-3. Async reset mixed with `disable iff` (SYNCASYNCNET)
- **Caught by:** lint.
- **Fix:** the whole block uses a synchronous active-low reset.

### RTL-4. `PERF_CYCLES` would count a stale busy time on an immediate `DESC_ALIGN`
- **Caught by:** code review before the first simulation.
- **Root cause:** the shared fail path added `cyc_q + 1`, and `cyc_q` still held the previous run's
  count.
- **Fix:** the START path fails directly and adds 0; the `DESC_ALIGN (head)` test checks
  `PERF_CYCLES == 0`.

### RTL-5. Bench round-robin reference not reset by a slow soft-reset write
- **Caught by:** review.
- **Root cause:** `CsdmaSim` cleared its "this write is a soft reset" flag every cycle, not on the
  handshake.
- **Fix:** clear it on the handshake.

### RTL-6. Mutation script reported every mutant caught by lint
- **Caught by:** reading the mutation output.
- **Root cause:** mutants left signals unused and `-Wall` failed the build, and the failed
  configure was reused for every later mutant; the sed separator `|` also appears in SystemVerilog.
- **Fix:** `-Wno-fatal`, a fresh build tree per mutant, separator `@`. Now all 6 mutants are caught
  by tests or SVA.

### RTL-7. Runner shifted every reported time by the setup register ops
- **Symptom:** first cross-check: 25 of 29 directed vectors diverged, e.g. `s4_2_single_transfer`
  irq edges `[[840,1],[1090,0]]` vs `[[800,1],[810,0]]`.
- **Caught by:** cross-check (spec-py vs rtl).
- **Root cause:** `chipsim_rtl_vec` charged every register access's bus cycles to reported time,
  even while the engine was idle, so `START` was accepted 6-7 cycles late.
- **Fix:** contract rule that ops issued while idle are free; reads while busy go through a
  zero-time debug read port (checked against the bus by `debug_port_matches_bus`); an `ADV`
  followed by a `W` stops one cycle early. Result: 28 of 29 clean (the 29th was SPEC-8).

### RTL-8. `P lat_rd 0x3` rejected
- **Caught by:** cross-check (`s5_1_latency_params`).
- **Root cause:** the runner parsed `P` values as decimal; the contract says `0x` hex.
- **Fix:** accept both.

### RTL-9. Runner hid the drain of a leftover burst
- **Symptom:** 256 B, BURST 4, SOFT_RESET at 700 ns, then three writes at the same instant: RTL done
  at 1570 ns with `PERF_CYCLES` 0x57, sc-at 1600 ns with 0x5a.
- **Caught by:** cross-check, leftover profile (rtl vs sc-at); first analysed as SystemC A6.
- **Root cause:** "idle, so register ops are free" looked only at channel `BUSY`. After an abort the
  AXI master still drains its leftover burst, and those real cycles were hidden.
- **Fix:** idle = no channel `BUSY` and the master's new `bus_busy` output low. Regression
  `rtl/tests/vec/leftover.vec`. The contract was updated to match.

### RTL-10. Reported clock went backwards after a drain
- **Symptom:** after RTL-9, `rand_leftover_s1_00022` had the RTL 50 ns early.
- **Caught by:** cross-check, then a per-op trace of the runner.
- **Root cause:** a free op froze the clock at `max(vector time, last reported time)`, snapping
  back the debt when a drain ended mid-run of writes.
- **Fix:** freeze at `max(current reported time, vector time)`. Result: leftover profile 120/120
  clean, directed set 29/29 clean on 4 models.

---

## Vectors, spec model and cross-check

### V-1. Generator: RAM-tail buffers bypassed the allocator
- **Caught by:** review (no symptom seen yet).
- **Root cause:** two channels of one contended vector could both pick `RAM_END - n` and share
  memory, breaking 4.5.
- **Fix:** `Allocator.take_tail` claims the tail once per vector.

### V-2. Generator: DST_BUSERR injection dropped the readback of a long chain
- **Caught by:** review.
- **Root cause:** chains over 16 descriptors share one destination buffer; injection popped it.
- **Fix:** drop only the descriptor's own buffer.

### V-3. Shrinker assumed divergence is monotone in a number
- **Caught by:** the shrinker demo with a planted bug.
- **Fix:** probe floor, 10, 20, 40 ... before bisecting.

### V-4. Compiler crashed with a traceback on YAML syntax errors
- **Fix:** catch `yaml.YAMLError` per file; quote comments that contain `: `.

### V-5. `s4_1_split_4k` filled too little source memory
- **Caught by:** `vectors.compile --check` (spec model vs hand-derived expectations).
- **Fix:** longer `MF`.

### V-6. Test expected the planted abort bug to show in `s2_2_start_gating`
- **Root cause:** its ABORT+START zeroes `BYTES_DONE` at once, so the planted bug is unobservable
  there; the cross-check was right.
- **Fix:** the test's expected set.

### V-7. Directed vectors acknowledged interrupts at the instant they were raised
- **Caught by:** the spec model after the set-wins change (SPEC-4): 19 vectors failed `--check`.
- **Fix:** every ack moved 10 ns after the WAIT; the generator steps off any same-instant set.

### V-8. Directed vectors restarted inside a leftover-burst window without saying so
- **Caught by:** cross-check (SPEC-8), then the new classifier `vectors/timing_class.py`, which
  found two more: `s4_3_abort_phases` c) and `s4_3_abort_boundary_and_idle` b), c).
- **Fix:** `s2_2_start_gating` moved to the `leftover` timing class (data still exact); the two
  abort vectors now restart when the cut-off burst ends.

### V-9. Generator: two register writes in one time step while a channel was busy
- **Caught by:** review while tightening the RTL tolerance to one cycle.
- **Root cause:** on the RTL each busy-time write costs one cycle, so the second landed two cycles
  late.
- **Fix:** at most one busy-time write per step, with a test over directed and random vectors.

### V-10. One-write-per-instant rule ignored the leftover drain
- **Symptom:** random cross-check, seed 7, 2000 vectors: 5 vectors (`rand_single_s7_00750`,
  `_01561`, `rand_leftover_s7_00245`, `_00917`, `_01053`) had the RTL 20-60 ns late.
- **Caught by:** cross-check; triaged by the RTL owner (`docs/bugs/rtl.md` ambiguity 11).
- **Root cause:** the rule counted the engine as idle once no channel was `BUSY`, but the contract
  counts a draining leftover burst as active. Shrunk repro: `W 0x180 0x413` / `W 0xc 0x1` /
  `W 0x10 0xdc01dd27` / `R 0x10` (R at 20 ns on rtl, 0 on spec-py).
- **Fix:** one shared rule, `vectors/timing_class.py:active_write_runs`, used by the generator,
  enforced by the compiler and the shrinker's validity check; regression test with the repro.

### V-11. Contended vectors started channels with several writes at one instant
- **Caught by:** cross-check contended timing report (sc-at vs rtl): max 540 ns.
- **Fix:** the contended profile follows the one-write rule too. The two worst vectors went from
  540 to 30 ns and 390 to 70 ns. What remains is SPEC-9.

### V-12. Undefined bytes were not propagated through later copies
- **Symptom:** seeds 7 and 11: 2 + 3 `leftover` vectors had rtl-only `MR` mismatches.
- **Caught by:** random cross-check.
- **Root cause:** an ABORT+START hit an overlapping descriptor (dst = src + 8), so the aborted
  chunk's undefined bytes were part of the restarted copy's source; the spec model marked the
  copy defined.
- **Fix:** a chunk that reads undefined bytes writes undefined bytes (`SpecModel.chunk_tainted`);
  test `test_copying_undefined_bytes_yields_undefined_bytes`.

---

## Harness

### H1. Every host-side stage died with `TypeError: can't concat NoneType to bytes`
- **Caught by:** the ladder's own exception guard (a raising stage becomes an ERROR result).
- **Root cause:** reading a non-blocking pipe through a text `TextIOWrapper`; a raw read returning
  `None` breaks CPython's buffer concatenation.
- **Fix:** `selectors` + `os.read()` on the raw fd. Covered by `test_qemu_launcher.py`.

### H2. Smoke stage "passed" zero tests
- **Caught by:** the stage's own check that refuses an empty TAP plan (`1..0`).
- **Root cause:** qtest paths are `/aarch64/chipsim-dma/<name>`; the QEMU README then documented
  `-p /chipsim-dma/<name>`, which selects nothing.
- **Fix:** the harness uses the `/aarch64/` paths (the QEMU README now does too).

### H3. Triage put a BL31 PC inside `bl1.elf`
- **Caught by:** reading the first real `triage.md`.
- **Root cause:** an image's span was min..max of all its symbols; BL1's BSS in secure SRAM made its
  span cover BL31's code.
- **Fix:** text symbols only, nearest symbol wins. Test
  `test_triage.py::test_bl1_bss_does_not_swallow_bl31`.

### H5. Triage lost the exception level on QEMU 11
- **Root cause:** QEMU 11 prints a 16-digit `PSTATE`; the parser expected QEMU 8.2's 8 digits.
- **Fix:** accept 8 to 16 digits; test `test_pstate_qemu11_is_64_bit`.

### H6. Bare-metal stage failed 6/32 tests: QEMU run without `-icount`
- **Caught by:** ladder stage `baremetal`, triage bundle with the DMA trace tail.
- **Root cause:** the abort and soft-reset tests race the engine in virtual time; without
  `-icount shift=0` virtual time is host time (see BM3).
- **Fix:** the stage always passes `-icount shift=0`. Then 32/32 pass.

### H8. A killed harness left its child running
- **Caught by:** checking the process table after stopping an `inject` run with SIGTERM.
- **Root cause:** children run in their own process group, so the signal never reached them, and
  SIGTERM skipped cleanup.
- **Fix:** SIGTERM becomes `SystemExit`; `run_logged` kills its child group on any exception; live
  QEMU runs are killed `atexit`.

---

## Boot chain

### B1. Buildroot refuses to start on the WSL build host
- **Root cause:** WSL appends the Windows `PATH` (with spaces); Buildroot rejects it.
- **Fix:** `build_rootfs.sh` drops `PATH` entries with whitespace or under `/mnt/`.

### B2. TF-A build: `contrib/dtc/libfdt/Makefile.libfdt` missing
- **Root cause:** TF-A keeps libfdt in a git submodule; a shallow clone leaves it empty.
- **Fix:** `boot/lib.sh fetch` initialises submodules.

### B3. U-Boot and Linux ran at EL1 instead of EL2
- **Symptom:** BL31 handed off with `SPSR = 0x3c5` (EL1h); Linux said `CPU: All CPU(s) started at
  EL1`.
- **Caught by:** decoding the SPSR while annotating the boot log for `docs/BOOT.md`.
- **Root cause:** QEMU `virt` implements EL2 only with `virtualization=on`; TF-A correctly entered
  the highest non-secure EL that existed.
- **Fix:** `-machine virt,secure=on,virtualization=on,gic-version=3`. Now `SPSR = 0x3c9` (EL2h).

---

## Bare-metal test

### BM2. `error_codes` CHAIN_LEN case compared 64 bytes that were never written
- **Root cause:** test bug. The self-linked descriptor has `len` 8, so only 8 bytes are written;
  the check used `MIN(BYTES_DONE, 64)`. The model was right (`ERR_CODE` 6, 256 descriptors, 2048
  bytes).
- **Fix:** compare `MIN(d0.len, 64)` bytes.

### BM3. `abort` and `soft_reset` lost their race on a loaded host
- **Symptom:** `chain finished before it could be aborted (... 8114 us after START, reference
  1971 us)`.
- **Root cause:** without `-icount`, `QEMU_CLOCK_VIRTUAL` follows host time. Measured with
  `CNTVCT`: 6-8 ms passed between the `START` write and the next read because the vCPU thread was
  descheduled. Not a model bug.
- **Fix:** `run.sh` uses `-icount shift=0` (the abort then lands at 2 descriptors + 1320 bytes every
  run); the tests detect a lost race, retry, then fail with "run QEMU with -icount".

---

## Linux driver and dmatest tooling

### D1. Console driver never saw a command finish
- **Root cause:** the serial console ends lines with `\r\r\n`; the marker pattern allowed one `\r`.
- **Fix:** any number of `\r`; numbered per-command markers so replies cannot be mismatched.

### D2. Guest helper reported the driver's `module` link as a bound device
- **Fix:** a bound device is an entry with a `driver` link.

### D3. Fault-injection run: transfers "lost" on a channel shared by several threads
- **Symptom:** `--fault desc:5`, 3 of 4 runs: 1-3 dmatest tests on channel 0 `timed out`;
  `PERF_BYTES` showed the hardware had copied them.
- **Caught by:** the runner's check that dmatest failures equal the driver's error count;
  diagnosed with a QEMU trace.
- **Root cause:** test design. A dmatest thread that ends with failures calls
  `dmaengine_terminate_sync()` on its channel, which kills the other threads' transfers. The
  trace also showed the driver handling the abort-vs-completion race correctly: the chain
  finished before `ABORT`, `ABORT` was ignored (4.4), and `terminate_all` cleared the stale
  `DONE` before the next `START`.
- **Fix:** fault mode runs only one thread per channel.

### D4. Fault-injection run: dmatest summary lines missing
- **Root cause:** (1) hundreds of "not copied" lines wrapped the 128 KiB printk ring; (2) dmatest's
  `wait` returns before a not-yet-scheduled thread has started.
- **Fix:** drain `dmesg -c` as it goes, `log_buf_len=8M`, wait for one summary line per thread.

### D5. Debug-kernel run failed on its own DMA-API debug banner
- **Root cause:** the splat check matched the two informational `DMA-API:` lines printed at boot.
- **Fix:** allow-list those two lines only.

### D6. Kernel version in `summary.json` truncated to `6.`
- **Root cause:** pexpect returned the shortest match before the line had fully arrived.
- **Fix:** the pattern requires the end of the line.

---

## Portability (macOS)

### P1. `sc_time(cyc(n), SC_NS)` ambiguous on macOS
- **Root cause:** `std::uint64_t` is `unsigned long` on Linux but `unsigned long long` on macOS,
  which made `sc_time(value_type, bool)` an equally good overload.
- **Fix:** `static_cast<double>` at four sites; same overload Linux already picked.

### P2. Verilator 5.054's FST writer needs lz4 outside clang's default path
- **Fix:** `build_rtl.sh` adds Homebrew's include and lib paths on Darwin only.

---

## Experiments (`docs/bugs/experiments.md`)

### X1 / Q5. QEMU's vector-platform RAM was not zero at start
- **Symptom:** experiment 1 (2529 vectors, 5 models, seed 2027): 2 vectors diverged, qemu only,
  memory only; e.g. `rand_single_s2027_01345` `MR 0x40000ff8 0x11` read ASCII `...virtio,mm` on
  qemu and zeros on the other four. Every register value, irq edge and time agreed.
- **Caught by:** cross-check (experiment 1).
- **Root cause:** the QEMU runner did not clear RAM, which a contract gap allowed: CONTRACT.md
  defined the vector platform's RAM but not its initial contents. spec-py, SystemC and the RTL bench start zeroed; QEMU's `virt` board writes
  its device tree at `0x4000_0000` even under `-accel qtest`. Both vectors read bytes no op wrote.
- **Fix (Q5):** CONTRACT.md now says RAM is zero at vector start. `qemu/run_vec.py` clears the
  first 2 MiB of RAM before the first op; `run_vec.py --check-ram` verifies all 128 MiB read zero
  and `qemu/tests/ram_zero.vec` checks it on every run. Re-run of the same 2529 vectors: 0
  divergences.

### X3 / D7. Stage 4 abort test missed its copy once in 20 ladder runs
- **Symptom:** experiment 4, run 10 of 20: `abort test: dma0chan0: FAIL not caught mid-flight:
  status 1 residue 0 after 0 us`. Every other stage and run passed.
- **Caught by:** ladder stage `linux` (ladder-reliability experiment).
- **Root cause:** the BM3 race. Stage 4 runs QEMU without `-icount`, so guest time follows the
  host clock; a vCPU stalled longer than the 11.8 ms copy finds it already complete. The test also
  could not tell "the chain finished just before `ABORT`" (legal, 4.4) from a broken abort.
- **Fix (D7):** a copy that completed before `terminate` is inconclusive and retried with a longer
  copy (8 MiB, then 12 MiB, at most 4 attempts; buffers now from `dma_alloc_coherent`). It fails
  only if every attempt was inconclusive or a real check fails.

### X4. Bare-metal stage failed a passing run: "boot banners missing: verdict"
- **Symptom:** experiment 4 re-run after D7, run 5 of 20: stage `baremetal` failed with `boot
  banners missing: verdict` while recording 32/32 passed; `console.log` shows
  `CHIPSIM-BAREMETAL: PASS (32 tests)`.
- **Caught by:** ladder stage `baremetal` (ladder-reliability experiment).
- **Root cause:** `expect()` matches on the console buffer including a partial last line, while
  `run.lines` holds only completed lines. The verdict is the last line before power-off, so it
  could still be partial when the banner timeline was built.
- **Fix:** `stage_baremetal` and `stage_boot` rebuild the timeline after `run.stop()`, which
  flushes the partial line. The next 20 consecutive ladders passed 20/20.

Measurement notes in the same file (not counted as bugs): `wall_s` covers different spans in
different runners (QEMU's includes start-up); `--bench` vectors start channels with several
writes at one instant; one experiment-2 run was discarded because the SystemC binary was rebuilt
mid-run (for S5).
