# ChipSim DMA: RTL implementation

Synthesizable SystemVerilog for the ChipSim 4-channel descriptor DMA engine
(`docs/REGISTERS.md`, spec v1.0), with a Verilator C++ testbench and the `chipsim_rtl_vec`
vector runner of `docs/CONTRACT.md`. It is the cycle-accurate model the other three models
(QEMU, SystemC LT, SystemC AT) are cross-checked against, and the timing reference under bus
contention (spec 5.2). Simulation only: it has not been run on an FPGA or silicon.

## Layout

| Path | What |
|---|---|
| `src/csdma_pkg.sv` | Constants (register map, field positions, error codes), internal types |
| `src/csdma_regs.sv` | AXI4-Lite slave, register file, `IRQ_STATUS`/`IRQ_MASK`, PERF counters, irq lines, debug read port |
| `src/csdma_channel.sv` | Per-channel descriptor-walk FSM (spec section 4) with a 16 x 64-bit chunk buffer |
| `src/csdma_arbiter.sv` | Round-robin arbiter, pointer starts at channel 0 |
| `src/csdma_axi_master.sv` | Shared AXI4 master: one burst on the bus at a time, abort draining |
| `src/csdma_top.sv` | Top level |
| `tb/axi_mem.{h,cpp}` | AXI4 memory model of the vector platform (`LAT_RD`, `LAT_WR`, DECERR outside RAM) |
| `tb/csdma_sim.{h,cpp}` | Verilated DUT + memory + AXI4-Lite BFM + irq recorder + bus monitor |
| `tb/vec_main.cpp` | `chipsim_rtl_vec`, the vector runner |
| `tb/unit_tests.cpp` | `chipsim_rtl_test`, self-checking unit tests and the timing table |
| `tests/vec/*.vec`, `tests/vec_smoke.py` | Runner smoke test (format, values, time accounting) |

## Block diagram

```
            AXI4-Lite slave (12-bit addr, 32-bit data)                    irq[3:0]
                         |                                                    ^
     +-------------------v----------------------------------------------------+------+
     | csdma_regs   ID/VERSION/CAPS, SOFT_RESET, IRQ_STATUS (W1C), IRQ_MASK, PERF_*  |
     |              CH_CTRL / CH_DESC_LO/HI per channel; START/ABORT/RST strobes      |
     +------+-----------------+-----------------+-----------------+-----------------+
            | cfg, strobes    | status, events (done/desc/err, bytes, cycles)      |
     +------v-----+    +------v-----+    +------v-----+    +------v-----+
     | channel 0  |    | channel 1  |    | channel 2  |    | channel 3  |  csdma_channel
     | walk FSM   |    | walk FSM   |    | walk FSM   |    | walk FSM   |  (+ 16x64 buffer)
     +------+-----+    +------+-----+    +------+-----+    +------+-----+
            | req / kill        | rd beats / wr data / wr resp      |
     +------v-------------------v-----------------v-----------------v------+
     | csdma_arbiter (round-robin, combinational grant, pointer on accept)  |
     | csdma_axi_master (one burst at a time, held copy for AXI stability)  |
     +----------------------------------+-----------------------------------+
                                        v
                AXI4 master: 40-bit addr, 64-bit data, INCR 1..16 beats, AxUSER[0]
```

## Design notes

**Register block.** AW and W are accepted together; the register changes on the accepting
edge and `BRESP` follows a cycle later. Reads return the state before the accepting edge.
`START`, `ABORT` and `SOFT_RESET` leave the block as one-cycle strobes on that same edge, so
a channel reacts on the edge the write is accepted, which is where the spec puts "the instant
of the START write". Non-32-bit or misaligned accesses get `SLVERR` and have no effect.

**Channel FSM.**

| State | Leaves when | To |
|---|---|---|
| `IDLE` | honoured START: head misaligned -> fail `DESC_ALIGN` at once | `FETCH_REQ` |
| `FETCH_REQ` | bus master takes the 4-beat read | `FETCH_DATA` |
| `FETCH_DATA` | last beat: any bad beat -> `DESC_BUSERR` | `DECODE` |
| `DECODE` | after exactly `T_DEC` cycles: `ZERO_LEN`, then `ADDR_ALIGN` | `RD_REQ` |
| `RD_REQ` | bus master takes the chunk read | `RD_DATA` |
| `RD_DATA` | last beat: any bad beat -> `SRC_BUSERR` | `WR_REQ` |
| `WR_REQ` | bus master takes the chunk write | `WR_RESP` |
| `WR_RESP` | BRESP: error -> `DST_BUSERR`; else chunk counted, then next chunk (`RD_REQ`), next descriptor (`CHAIN_LEN`/`DESC_ALIGN` checks, `FETCH_REQ`), or done (`IDLE`) | |

The chunk size `n = min(B, rem, 4096 - s%4096, 4096 - d%4096)` is combinational from the
channel's registers; `ceil(n/8)` beats, with `WSTRB = (1 << n%8) - 1` on the last beat of a
partial final chunk. Inside one edge the FSM applies internal events first, then `ABORT`,
then `START` (see `docs/bugs/rtl.md`, ambiguity 1).

**Bus master and arbiter.** In a cycle where the bus is free, the arbiter's winner goes onto
AR (or AW + first W beat) combinationally from flops, so a step begins in the cycle right
after the previous one ends; this is what makes the spec 5.1 timing exact. If the slave stalls
the address phase, the master's held copy keeps the AXI payload stable. A burst owns the bus
from its address phase to its last read beat or its write response. The arbiter pointer
moves past the winner on every accepted burst. An aborted channel's burst cannot be recalled
on AXI; it drains with `WSTRB = 0` on the remaining beats and its responses are dropped
(`docs/bugs/rtl.md`, ambiguity 5). Address bits above 40 travel as `AxUSER[0]`, which the
platform answers with `DECERR` (ambiguity 4).

**Assertions** (`--assert`, active in every simulation): AR/AW/W valid-payload stability, no
AR/AW burst crosses 4 KiB, bursts 8-byte aligned and at most 16 beats, never AR and AW at
once, R/B only for an outstanding burst, at most one burst outstanding (handshake counter),
`BUSY`/`DONE`/`ERROR` one-hot-or-zero, `ERROR` iff `ERR_CODE != 0`, `BUSY` iff FSM not idle,
chunk geometry (non-empty, within `B`, `rem` and both 4 KiB pages), beat counts per burst,
`CH_DESC_COUNT <= 256`, arbiter grant is a requester, the irq line equation of spec 2.1
(written out independently), reserved `IRQ_*` bits zero, AXI4-Lite response stability.

## Measured timing vs spec 5.1 (one channel busy)

Event time = cycles from the edge that accepts the `START` write to the edge that raises the
channel's interrupt line (for `ABORTED`: from the edge that accepts the `ABORT` write).
"spec" is the 5.1 formula, computed in the test from the reference chunking of 4.1.

Regenerate: `tools/wsl 'scripts/build_rtl.sh --test'` (or `$CHIPSIM_WORK/out/rtl/chipsim_rtl_test`
on the build host); the table is printed at the end.

| case | LAT_RD/WR | spec | RTL | delta |
|---|---|---|---|---|
| 1 desc, 8 B | 2/2 | 14 | 14 | 0 |
| 1 desc, 13 B (partial last beat) | 2/2 | 16 | 16 | 0 |
| 1 desc, 128 B, BURST=4 | 2/2 | 44 | 44 | 0 |
| 1 desc, 4096 B, BURST=4 (32 chunks) | 2/2 | 1160 | 1160 | 0 |
| 1 desc, 4096 B, BURST=0 (512 chunks) | 2/2 | 3080 | 3080 | 0 |
| 1 desc, 1000 B, 4 KiB splits | 2/2 | 294 | 294 | 0 |
| 1 desc, 256 B | 1/1 | 75 | 75 | 0 |
| 1 desc, 256 B | 3/5 | 89 | 89 | 0 |
| 1 desc, 256 B, BURST=2 | 8/2 | 158 | 158 | 0 |
| 1 desc, 300 B, BURST=3 | 4/4 | 126 | 126 | 0 |
| 3-desc chain (200 B, 4100 B, 77 B) | 2/2 | 1264 | 1264 | 0 |
| 3-desc chain, DESC_IRQ_ALL | 2/2 | 1264 | 1264 | 0 |
| DESC irq of descriptor 0 of 2 | 2/2 | 80 | 80 | 0 |
| DESC_ALIGN (head) | 2/2 | 0 | 0 | 0 |
| DESC_ALIGN (next) | 2/2 | 22 | 22 | 0 |
| DESC_BUSERR | 2/2 | 6 | 6 | 0 |
| DESC_BUSERR (next above 40 bits) | 2/2 | 20 | 20 | 0 |
| ZERO_LEN (also with misaligned src) | 2/2 | 8 | 8 | 0 |
| ADDR_ALIGN (src / dst) | 2/2 | 8 | 8 | 0 |
| SRC_BUSERR (chunk 1 / chunk 3) | 2/2 | 26 / 98 | 26 / 98 | 0 |
| DST_BUSERR (chunk 1) | 2/2 | 38 | 38 | 0 |
| DST_BUSERR (dst above 40 bits, desc 2) | 2/2 | 124 | 124 | 0 |
| CHAIN_LEN (self loop, 256 x 14) | 2/2 | 3584 | 3584 | 0 |
| ABORTED (on / 1 edge before a chunk completion) | 2/2 | 0 | 0 | 0 |

Every case is exact. There is no extra cycle anywhere, because (a) START/ABORT act on the
accepting edge, (b) the bus master issues a granted request in the same cycle, and (c) the
memory model's `LAT_RD`/`LAT_WR` are defined as seen by the master (see `tb/axi_mem.h`).

**Register access in vectors.** On the AXI4-Lite interface a write is accepted one cycle
after it is driven and a read takes two cycles. `chipsim_rtl_vec` keeps this out of the
reported time where the contract allows (docs/CONTRACT.md, "Time model"):

- while the engine is idle (no channel `BUSY` **and** no burst in flight on the AXI master,
  not even a leftover one draining after an abort or soft reset), register ops are real bus
  accesses but free in vector time, so a `START` is accepted at vector time "now" and events
  land exactly at the 5.1 times;
- otherwise (busy, or a leftover burst draining), `R` is a zero-time backdoor read through the debug read port
  (`dbg_raddr`/`dbg_rdata`, the same `reg_read()` function as the AXI4-Lite slave; the
  `debug_port_matches_bus` test checks them against each other on every register, 3283
  times, during a 2-channel transfer); `W` is a real bus write costing one cycle;
- an `ADV` immediately followed by a `W` stops one cycle early, so the write is accepted
  exactly at the vector time. A `W` right after a `WAIT` lands one cycle (10 ns) late.

**Known timing difference vs the spec: restart after an abort.** An `ABORT` (or soft reset)
cannot recall a burst already on the AXI bus. If a new `START` follows while that orphaned
burst is still running, its first fetch waits until the burst ends: up to `LAT_RD + 16` or
`LAT_WR + 16` cycles, also counted in `PERF_CYCLES`. Measured in the directed vector
`s2_2_start_gating` (ABORT+START 26 cycles into a chunk, during its write burst): +10 cycles
(+100 ns) on the restarted chain's completion, `PERF_CYCLES_LO` 672 vs 662. Spec 4.3/5.1
assume the fetch starts at the instant of the `START`; see `docs/bugs/rtl.md`.

## Contention

Round-robin order is checked on every arbitration against a reference model in the bench
(`CsdmaSim::rr_*`, 2- and 4-channel tests, also across soft reset); `a_one_burst` checks that at
most one burst is ever outstanding.

## Build, lint, test

Everything runs on the Linux build host (`tools/wsl '<cmd>'` from a Mac):

```
scripts/build_rtl.sh            # verilate + build; installs $CHIPSIM_WORK/out/rtl/{chipsim_rtl_vec,chipsim_rtl_test}
scripts/build_rtl.sh --lint     # verilator --lint-only -Wall --assert (no waivers needed)
scripts/build_rtl.sh --test     # lint + build + unit tests + vector smoke test
rtl/tests/mutants.sh            # slow: 6 deliberate RTL bugs, each must be caught
```

Last run (2026-12-04, Verilator 5.020): `--test` -> 18 tests / 4464 checks passed, timing table
all 0, `vec smoke: 40/40 checks passed`; `mutants.sh` -> 6/6 CAUGHT (one by SVA
`a_chunk_geom`, five by test checks).

Cross-check against the Python spec model (directed vectors):
`python3 -m harness.crosscheck --models spec-py,rtl --vectors vectors/directed -j 3 --out results/crosscheck/rtl-dbg`
-> 28 of 29 vectors clean; the one divergence was the abort-restart case above, which the
spec now describes (REGISTERS.md 5.2 "Leftover bursts"). Latest runs, 4 models on the directed
set: 29/29 clean, spec-py:rtl max |dt| 10 ns (tolerance 10 ns). Leftover-burst profile
(`vectors.gen --seed 1 --count 120 --profile leftover`, rtl vs sc-at): 120/120 clean;
`timing_leftover_report` n=3735, max |dt| 40 ns, mean |dt| 0.23 ns, 3716 within 10 ns. Every
larger difference is the RTL being later by the register writes issued while a leftover burst
drains (1 cycle each, counted per CONTRACT), e.g. `rand_leftover_s1_00100`: 7 writes at one
vector instant, 2 of them during the drain, START (and its `DESC_ALIGN`) 20 ns later than sc-at,
whose register writes are zero-time.

## Runner

```
chipsim_rtl_vec --vec in.vec --out out.jsonl [--param lat_rd=N --param lat_wr=N] [--trace file.fst]
```

Time model: see "Register access in vectors" above. Exit 0 = ran to `END`; 1 = runtime error (failed SVA, hang, memory op outside RAM);
2 = bad command line or malformed vector (including `lat_rd`/`lat_wr` = 0, which an AXI
memory cannot do). `P` values may be `0x` hex or decimal; `--param` overrides them.

## Waveforms

`--trace out.fst` on the runner, or `chipsim_rtl_test --trace-dir DIR [--filter name]`
(one FST per test). View with GTKWave: `gtkwave out.fst`. Time unit 1 ns, clock 10 ns,
rising edges at multiples of 10 ns.

## Known limits

See `docs/bugs/rtl.md` for every spec ambiguity and the reading taken. The main behavioural
one: an abort or soft reset cannot recall write beats already accepted by memory (AXI has no
cancel), so up to one in-flight chunk can be partially written. Spec 4.3 was changed to
match: those destination bytes are undefined.
