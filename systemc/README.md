# SystemC TLM-2.0 models of the ChipSim DMA engine

Two models of the block in `docs/REGISTERS.md`, both TLM-2.0 with the generic payload,
built against Accellera SystemC 3.0.3 (pinned in `scripts/versions.env`):

| Style | Class | Transport | Timing |
|---|---|---|---|
| LT (loosely timed) | `DmaLt` | `b_transport`, DMI, temporal decoupling | reference timing per channel (5.1), no contention |
| AT (approximately timed) | `DmaAt` | `nb_transport_fw/bw`, 4-phase base protocol, PEQs | burst-level bus occupancy, round-robin arbitration (5.2) |

## Build and test

```
scripts/build_systemc.sh --test        # on the Ubuntu 24.04 build host (from a Mac: tools/wsl '...')
```

The script clones SystemC at the pinned tag into `$CHIPSIM_WORK/src/systemc`, builds it once as a
static C++17 library (`build/systemc-lib`, installed to `out/systemc/sdk`), then builds this
directory with CMake/Ninja in `build/systemc` and copies the runner to
`$CHIPSIM_WORK/out/systemc/chipsim_sc_vec`. `--test` runs CTest: 69 tests (each unit-test case
in each style it applies to, one process per case, plus the vector checks below).

## Layout

| File | What it is |
|---|---|
| `src/dma_core.*` | Register file and channel state: everything in the spec that does not depend on how bus time is modelled (2, 4.2 state updates, 4.3/4.4/6 register effects, 7). No SystemC process. |
| `src/dma_engine.*` | `DmaEngine` base: register target socket, the four `irq` outputs, one thread per channel running the chain walk (4.1, 4.2). Bus access is four virtual primitives: `bus_read`, `bus_write`, `elapse`, `sync`. |
| `src/dma_lt.*` | `DmaLt`: the primitives with `b_transport`, `tlm_quantumkeeper` and DMI. |
| `src/dma_at.*` | `DmaAt`: the primitives with `nb_transport`, a payload pool, a PEQ and the channel arbiter. |
| `src/bus.*` | `Bus`: address decode, burst timing (LAT_RD, LAT_WR, 8 bytes per beat, 1 beat per cycle), AT occupancy and round-robin among initiator ports, DMI forwarding and invalidation. |
| `src/memory.*` | `Memory`: RAM at a configurable base/size, error response outside it, all four target interfaces, zero latency. |
| `src/platform.*` | `VecPlatform` (RAM at 0x4000_0000, 128 MiB, everything else a bus error) and `Testbench`, which drives it from `sc_main`. |
| `src/vec.*`, `src/sc_vec_main.cpp` | `.vec` parser, interpreter and `chipsim_sc_vec`. |
| `tests/test_dma.cpp` | Unit tests (tiny harness in `tests/harness.h`). |
| `tests/vec/*.vec` | Hand-written vectors; `tests/vec_lt_vs_at.py` runs each in both styles and requires identical results. |
| `tests/vec_at/*.vec` | Contended vectors, AT only, checked against hand-computed times by `tests/vec_expect.py`. |

The chain walk is written once (`DmaEngine::walk_chain` and `copy`), so the two styles cannot
disagree about chunking, error priority, descriptor latching or counter updates. They differ
only in how a burst spends time.

## Where the time goes

All bus and memory latency lives in `Bus`. A burst of `b` beats costs `LAT_RD + b` (read) or
`LAT_WR + b` (write) cycles of 10 ns; a bus error costs the same and is reported at the end of
the burst, which gives the detection times of the 5.1 failure table. `T_DEC` is the engine's own
time (`elapse`). The memory takes zero time, so LT and AT share it.

## LT: what temporal decoupling skips

Each channel thread keeps a local time offset in its own `tlm_quantumkeeper`. A burst is a
`b_transport` call (or a `memcpy` through DMI) that adds the burst's cost to that offset and
returns at once. The thread only calls `wait()` when the offset reaches the global quantum
(`DmaLt::sync_if_needed`), so with a large quantum it copies many chunks without ever yielding to
the kernel: no events, no context switches.

Two rules keep this exact where it matters:
- **Sync before anything software can be notified of.** `DmaEngine::walk_chain` calls `sync()`
  before every change of `IRQ_STATUS` and every exit from `BUSY` (done, error). So interrupt
  edges, `CH_STATUS`, `PERF_CYCLES` and the end of every run happen at their exact instants
  whatever the quantum.
- **Abort and reset are seen at once.** The quantum keeper's `sync()` is a plain `wait(t)`;
  `DmaLt::sync` waits on `wake(ch)` as well, so ABORT and SOFT_RESET stop the thread at the
  instant of the register write.

### The quantum (`--quantum-ns N`)

The default quantum is one bus clock (10 ns). Every step of the walk lasts at least one cycle,
so the thread then synchronises after every burst and every decode, and every observable
matches the spec exactly. (A quantum of 0 behaves the same.) The unit tests and
`lt_equals_at_random` hold LT to that, ABORT included.

With a larger quantum the thread runs up to one quantum ahead of simulated time between
synchronisations. What degrades, exactly:

| Observable | With a large quantum | Why |
|---|---|---|
| `CH_BYTES_DONE`, `CH_DESC_COUNT`, `CH_CUR_DESC`, `PERF_BYTES` read while `BUSY` | run ahead: show chunks whose write burst has not ended yet (up to one quantum's worth) | they are updated when the thread processes the chunk, at a simulated time up to one quantum before the chunk's end |
| Destination memory while `BUSY` | written early | data moves inside `b_transport`/DMI. Not observable by a correct vector (4.5) |
| ABORT | the abort instant is exact (status, `ERR` edge, `PERF_CYCLES`), but chunks that end after the abort and inside the current quantum have already been counted and written; only the chunk being waited on is undone | the thread can only be stopped while it waits; work it did ahead of time is already done |
| SOFT_RESET | same as ABORT for memory; registers are reset exactly | as above |
| Interrupt edges, `CH_STATUS` after the run, `IRQ_STATUS`, `PERF_CYCLES`, final memory, WAIT times | **exact** | sync before every `IRQ_STATUS` change and exit from `BUSY` |

`lt_large_quantum` (1 us quantum) shows both sides: `CH_BYTES_DONE` is already non-zero 10 ns after
START (the reference says 0 until 440 ns), while the interrupt still rises at exactly 11600 ns.

Under contention LT keeps reference timing per channel (5.2): `Bus::b_transport` models no
occupancy, so four busy LT channels finish as if each were alone.

### DMI

After the first successful `b_transport` with `is_dmi_allowed()`, `DmaLt` asks for a DMI pointer
and uses it for every later burst it covers (all of RAM). Addresses outside RAM never get one, so
bursts that end in a bus error always go through `b_transport`. The timing is the same either way:
`Bus::get_direct_mem_ptr` reports the cost of a one-beat access (`LAT + 1` cycles) as the DMI
latency and the engine adds `b - 1` cycles per burst. `--no-dmi` turns it off (`lt_no_dmi`).

A DMI pointer must be invalidated whenever what it promises stops being true: the memory going
away or changing its mapping, or the timing it carries changing. In this platform the second can
happen: `Bus::set_latency` calls `invalidate_direct_mem_ptr` on every initiator, because each
grant carries the latency the bus had when it was given. `lat_params_and_dmi_invalidation`
changes the latencies between two transfers and fails if the stale latency is used.

### Abort in LT

Data moves when a write burst is issued, before the burst's end. When ABORT or SOFT_RESET
interrupts the wait for that end, `DmaLt::bus_write` restores the destination from a pre-image it
saved with `transport_dbg` (debug transport takes no simulated time). The spec (4.3) allows the
in-flight chunk's bytes to be old or new once its write burst has begun; this model always
leaves them old, and the tests pin that.

## AT: bursts, phases and arbitration

A burst is one transaction from a `PayloadPool` (memory-managed, so a cancelled payload is never
reused while a phase for it is still queued):

1. The channel asks the engine's arbiter for the master port (`acquire_port`). The four channels
   share one port (5.2); the arbiter grants it round-robin (the pointer names the
   highest-priority channel, 0 after reset, g + 1 after a grant to g), and only once all
   activity at the current instant has settled (`sc_pending_activity_at_current_time`), so
   every channel that wants the port at time t competes, whatever delta cycle it asked in.
   A register write at t is applied after that settling (4.4), so a START at t can raise a
   fetch request after a grant was already made at t. 5.2 says all requests of one cycle
   compete together, so `preempt_same_instant_grant` takes such a grant back (it has not
   used a bus cycle) when the new request has priority under the pointer the grant was made
   with, and arbitration runs again (`same_instant_start_competes`,
   `tests/vec_at/same_instant_start.vec`).
2. `BEGIN_REQ` goes to the bus, which queues it (PEQ, then a queue per initiator port) and
   answers `END_REQ` when the bus is free (round-robin between ports).
3. At the burst's last beat the bus hands the payload to the memory (which completes in the
   call), frees the bus, and sends `BEGIN_RESP`. The engine's PEQ delivers it; the engine replies
   `END_RESP`.

Decode (`T_DEC`) runs without the port. With one channel busy nothing ever waits, so AT gives the
5.1 reference timing exactly (`lt_equals_at_random`, and the vectors in both styles). With
several busy channels, bursts are serialised and the bus never idles while a channel waits
(`at_contention_2`, `at_contention_4` check the grant order and completion times against a hand
schedule).

ABORT and SOFT_RESET while a burst is in flight send the ignorable extended phase
`CANCEL_REQ`. The transaction is over for the engine and its data never reaches the memory, so
an aborted write writes nothing. A request still waiting for the bus leaves the queue, but a
burst already on the bus cannot be recalled (5.2 "Leftover bursts"): it holds the bus until its
last beat and the next bus user waits for it. So an `ABORT|START` that lands inside a write
burst restarts late by the rest of that burst (`abort_and_restart`, `abort_leftover_burst`),
as the RTL does; LT keeps reference timing. A burst granted at the very instant of the ABORT
has not used a cycle of the bus and is dropped outright: the hardware's own events at T (the
previous burst ending) come first, the ABORT second, and the next burst would only start
after that (`abort_restart_at_chunk_boundary`).

`DmaAt::observe_bursts` reports every burst (channel, grant time, end time) for tests and traces.

## Same-instant ordering (REGISTERS.md 4.4)

`Testbench` drives the platform from `sc_main` between `sc_start` calls. Before and after every
access it runs all activity left at the current instant (`Testbench::settle`), so internal events
at time T are applied before a register access at T, and the zero-time effects of a write (a
START that fails DESC_ALIGN at once, an interrupt line rising when IRQ_MASK is written) are
visible to the next access at the same T. `DmaCore` keeps the `IRQ_STATUS` bits set at the
current instant, so a W1C at that instant cannot clear them (set wins).

## Vector runner

```
chipsim_sc_vec --style lt|at (--vec in.vec | --bench SPEC) --out out.jsonl
               [--param lat_rd=N] [--param lat_wr=N] [--quantum-ns N] [--no-dmi] [--emit-vec F]
```

Implements `docs/CONTRACT.md` (ops, JSON lines, irq edges with exact times, FNV-1a, xorshift32,
WAIT). `--param` overrides a `P` line; `lat_rd`/`lat_wr` below 1 are rejected (exit 2). The header
record carries an extra `"opts"` object (LT: quantum and DMI). `wall_s` is measured around the
op loop only, after parsing and elaboration.

Benchmark hook: `--bench channels=N,desc=K,len=L,burst=B` builds a vector in memory (N channels
each walking K descriptors of L bytes with that BURST, all started at t = 0; waits for all, reads
status, perf counters and destination hashes). With `--param`, `--quantum-ns` and `--no-dmi`
this sweeps every knob of the planned experiments; `--emit-vec` writes the generated vector so
the same workload can be replayed on QEMU and RTL. Example (lat 2/2, measured):

| Run | `channels=4,desc=64,len=4096,burst=4` end of last channel |
|---|---|
| `--style lt` | 742400 ns = 64 * (8 + 32 * 36) cycles, every channel (no contention) |
| `--style at` | 2964480 ns = 4 * 64 * (6 + 32 * 36) cycles: the bus is never idle |
