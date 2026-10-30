# ChipSim DMA Engine: Hardware Specification

**Spec version 1.0.** This document is the single source of truth for the block. Every model
(QEMU, SystemC LT, SystemC AT, RTL) and all software (bare-metal test, Linux driver) is written
from this text. When two models disagree, the spec text is fixed first, then the models.
Changes bump the version and get a line in the changelog at the bottom.

The machine-readable register description is `spec/chipsim_dma.yaml`. Headers, tables and
decoders are generated from it (`tools/regmap`). If the YAML and this prose disagree, that is a
spec bug.

Terms: **RO** read-only, **RW** read/write, **W1C** write 1 to clear, **W1S** write 1 to set
(self-clearing, reads 0), **RAZ/WI** reads as zero, writes ignored.

## 1. Overview

A 4-channel, descriptor-based memory-to-memory DMA engine.

- One 4 KiB register window (slave interface), 32-bit registers, little-endian.
- One bus-master interface, 64-bit data (8 bytes per beat), shared by all channels.
- One level-sensitive interrupt line per channel.
- Software builds a linked chain of 32-byte descriptors in memory, points a channel at the head,
  and writes START. The engine walks the chain, copying `len` bytes from `src` to `dst` for each
  descriptor.

Only aligned 32-bit register accesses are defined. Other access sizes are not supported; models
reject them (bus error) and no test may use them.

## 2. Register map

All offsets are from the base of the register window. Any offset not listed is RAZ/WI, and so
is every bit of a listed register that is not part of a named field.

### 2.1 Global registers

| Offset | Name | Access | Reset | Description |
|---|---|---|---|---|
| 0x000 | `ID` | RO | 0x43534D44 | ASCII "CSMD", most significant byte first ('C' is bits [31:24]) |
| 0x004 | `VERSION` | RO | 0x00010000 | [31:16] major = 1, [15:0] minor = 0 |
| 0x008 | `CAPS` | RO | 0x08281004 | [3:0] `NUM_CH` = 4; [15:8] `MAX_BURST` = 16 beats; [23:16] `ADDR_BITS` = 40; [31:24] `BUS_BYTES` = 8 |
| 0x00C | `SOFT_RESET` | W1S | 0 | [0] `RST`: writing 1 resets the whole block (section 6). Reads 0 |
| 0x010 | `IRQ_STATUS` | W1C | 0 | [3:0] `DONE[ch]`, [11:8] `DESC[ch]`, [19:16] `ERR[ch]`. Other bits RAZ/WI |
| 0x014 | `IRQ_MASK` | RW | 0 | Same layout as `IRQ_STATUS`. 1 = interrupt enabled. Other bits RAZ/WI |
| 0x020 | `PERF_CYCLES_LO` | RO | 0 | Low half of the 64-bit busy-cycle counter (section 7) |
| 0x024 | `PERF_CYCLES_HI` | RO | 0 | High half |
| 0x028 | `PERF_BYTES_LO` | RO | 0 | Low half of the 64-bit bytes-copied counter |
| 0x02C | `PERF_BYTES_HI` | RO | 0 | High half |

Interrupt line `n` is high exactly when
`(IRQ_STATUS & IRQ_MASK) & ((1 << n) | (1 << (8 + n)) | (1 << (16 + n)))` is non-zero.

### 2.2 Channel registers

Channel `n` (0..3) lives at `0x100 + n * 0x40`. Offsets below are relative to that.

| Offset | Name | Access | Reset | Description |
|---|---|---|---|---|
| 0x00 | `CH_CTRL` | RW | 0 | [0] `ENABLE` RW; [1] `START` W1S; [2] `ABORT` W1S; [4] `DESC_IRQ_ALL` RW; [10:8] `BURST` RW. Other bits RAZ/WI |
| 0x04 | `CH_STATUS` | RO | 0 | [0] `BUSY`; [1] `DONE`; [2] `ERROR`; [11:8] `ERR_CODE` |
| 0x08 | `CH_DESC_LO` | RW | 0 | Head descriptor address, low 32 bits |
| 0x0C | `CH_DESC_HI` | RW | 0 | Head descriptor address, high 32 bits. Bits above `ADDR_BITS` (bits [31:8] of this register) are RAZ/WI |
| 0x10 | `CH_CUR_DESC_LO` | RO | 0 | Address of the descriptor being processed, low 32 bits |
| 0x14 | `CH_CUR_DESC_HI` | RO | 0 | High 32 bits |
| 0x18 | `CH_BYTES_DONE` | RO | 0 | Bytes copied since the last START (wraps at 2^32) |
| 0x1C | `CH_DESC_COUNT` | RO | 0 | Descriptors completed since the last START |

`CH_CTRL` details:
- A single write may set several bits. They are applied in this order: `ENABLE`, `DESC_IRQ_ALL`
  and `BURST` are stored first, then `ABORT` is evaluated, then `START`.
- `BURST` is log2 of the maximum burst length in beats: 0..4 give 1, 2, 4, 8, 16 beats. Values
  5..7 are stored as written and behave as 4. The value used for a descriptor's chunks is
  sampled at the instant that descriptor's fetch begins.
- `START` is honoured only if `ENABLE` is 1 (after this write) and `BUSY` is 0 (after `ABORT`
  in this same write has been applied). Otherwise it is ignored silently.
- `ABORT` is honoured only if `BUSY` is 1. Otherwise it is ignored silently.
- Clearing `ENABLE` while `BUSY` does not stop the transfer. `ENABLE` only gates `START`.
- `CH_DESC_LO/HI` writes are ignored while `BUSY` is 1.

`ERR_CODE` values:

| Code | Name | Raised when |
|---|---|---|
| 0 | `NONE` | no error |
| 1 | `DESC_BUSERR` | bus error while fetching a descriptor |
| 2 | `SRC_BUSERR` | bus error while reading source data |
| 3 | `DST_BUSERR` | bus error while writing destination data |
| 4 | `DESC_ALIGN` | descriptor address not 32-byte aligned |
| 5 | `ZERO_LEN` | descriptor `len` is 0 |
| 6 | `CHAIN_LEN` | chain longer than 256 descriptors |
| 7 | `ABORTED` | software wrote `ABORT` |
| 8 | `ADDR_ALIGN` | descriptor `src` or `dst` not 8-byte aligned |

## 3. Descriptor format

32 bytes, little-endian, at a 32-byte aligned address.

| Offset | Field | Size | Description |
|---|---|---|---|
| 0x00 | `src` | 8 | Source address. Must be 8-byte aligned |
| 0x08 | `dst` | 8 | Destination address. Must be 8-byte aligned |
| 0x10 | `len` | 4 | Bytes to copy. Any non-zero value |
| 0x14 | `flags` | 4 | [0] `LAST`: final descriptor of the chain. [1] `IRQ`: raise `DESC[ch]` when this descriptor completes. Bits [31:2] are reserved and ignored |
| 0x18 | `next` | 8 | Address of the next descriptor. Ignored when `LAST` is set |

Address bits above `ADDR_BITS` (40) in `src`, `dst` and `next` must be zero. If they are not,
the access is a bus error on that address. (The head pointer cannot have such bits: they are
RAZ/WI in `CH_DESC_HI`.)

## 4. Operation

### 4.1 Chunks

Data moves in **chunks**. With `s` and `d` the current source and destination addresses,
`rem` the bytes remaining in the descriptor, and `B = 8 << min(BURST, 4)` bytes:

```
n = min(B, rem, 4096 - (s mod 4096), 4096 - (d mod 4096))
```

A chunk never crosses a 4 KiB boundary on either side. A chunk is `ceil(n / 8)` beats.

A chunk is **atomic**:
1. All `n` source bytes are read. If any byte is a bus error, the chunk fails with
   `SRC_BUSERR` and nothing is written.
2. All `n` destination bytes are written. If any byte is a bus error, the chunk fails with
   `DST_BUSERR` and **no byte of this chunk is written**.

Earlier chunks of the same descriptor stay written. Overlapping `src` and `dst` ranges are
allowed and behave exactly as this forward chunk-by-chunk rule produces.

### 4.2 Chain walk

On an honoured `START` for channel `n`:

1. `BUSY` = 1, `DONE` = 0, `ERROR` = 0, `ERR_CODE` = 0, `CH_BYTES_DONE` = 0,
   `CH_DESC_COUNT` = 0, `cur` = `CH_DESC_HI:LO`. `IRQ_STATUS` is not touched.
2. For each descriptor:
   1. `CH_CUR_DESC` = `cur`.
   2. If `CH_DESC_COUNT` is already 256, fail with `CHAIN_LEN`.
   3. If `cur` is not 32-byte aligned, fail with `DESC_ALIGN`.
   4. Fetch the 32 descriptor bytes at `cur` (a 4-beat read). The whole descriptor is latched
      before any data moves. On a bus error, fail with `DESC_BUSERR`.
   5. If `len` is 0, fail with `ZERO_LEN`. Then, if `src` or `dst` is not 8-byte aligned, fail
      with `ADDR_ALIGN`. (`ZERO_LEN` wins if both apply.)
   6. Copy the data chunk by chunk (4.1). After each successful chunk, `CH_BYTES_DONE` and
      `PERF_BYTES` grow by `n`.
   7. On the last chunk: `CH_DESC_COUNT` += 1. If the descriptor's `IRQ` flag or
      `CH_CTRL.DESC_IRQ_ALL` is set, set `IRQ_STATUS.DESC[n]`.
   8. If `LAST` is set: `BUSY` = 0, `DONE` = 1, set `IRQ_STATUS.DONE[n]`, stop.
      Otherwise `cur` = `next` and continue.

On any failure: `BUSY` = 0, `DONE` = 0, `ERROR` = 1, `ERR_CODE` = the code, set
`IRQ_STATUS.ERR[n]`. `CH_CUR_DESC` keeps pointing at the failing descriptor.
`CH_BYTES_DONE` and `CH_DESC_COUNT` keep their values.

When a descriptor completes and the chain ends on the same event, `DESC[n]` and `DONE[n]` are
set at the same instant.

### 4.3 Abort

An honoured `ABORT` takes effect at the instant of the register write:
- Chunks that completed at or before that instant stay written and counted.
- The in-flight chunk, if any, is not counted. If its write burst had already begun, its
  destination bytes are **undefined**: each byte holds either its old value or the new one. A
  bus cannot recall beats the memory has already accepted. If the write burst had not begun,
  nothing is written.
- The channel fails with `ABORTED` (so `ERR[n]` is raised).

### 4.4 Events and register accesses at the same instant

When an internal event (a chunk completing, a chain finishing, an error) and a register access
fall on the same instant, the internal event is applied first. So:
- A read at that instant sees the state after the event.
- An `ABORT` written at the instant the chain finishes is ignored, because `BUSY` is already 0.
- An `ABORT` and `START` in one write abort the running chain and start a new one.
- **Set wins over clear.** A W1C write to `IRQ_STATUS` does not clear a bit that the hardware
  set at that same instant. No interrupt can be lost to a racing acknowledge.

### 4.5 What software must not rely on

These are deliberately left open so a fast functional model and a timed model can both be
correct. Tests and vectors must not depend on them.

- **Destination contents before completion.** The bytes of a descriptor's destination are
  only guaranteed once that descriptor's completion is visible in a register
  (`CH_DESC_COUNT`, `CH_STATUS`, `IRQ_STATUS`) or after the channel leaves `BUSY`.
- **The in-flight chunk after an abort or reset.** Its destination bytes are undefined (4.3,
  section 6).
- **Interleaving between channels.** When two channels are busy at once, the relative order of
  their chunks is not defined. Concurrent channels must not touch the same memory, including
  each other's descriptors.
- **Mid-flight progress under contention.** `CH_BYTES_DONE`, `CH_DESC_COUNT` and
  `CH_CUR_DESC` read while `BUSY` are exact only when one channel is busy. With several busy
  channels they are timing-dependent.

## 5. Timing

Timing is part of the spec. It is expressed in bus clock cycles.

| Parameter | Default | Meaning |
|---|---|---|
| `CLK_PERIOD_NS` | 10 | Bus clock period (100 MHz) |
| `LAT_RD` | 2 | Cycles from a read burst's request to its first beat |
| `LAT_WR` | 2 | Cycles of write-burst overhead (address and response) |
| `T_DEC` | 2 | Cycles to decode a fetched descriptor |
| `FETCH_BEATS` | 4 | Beats in a descriptor fetch |

`LAT_RD` and `LAT_WR` are properties of the bus and memory, so they are model parameters, not
registers. Every model accepts them as parameters. Both must be at least 1.

### 5.1 Reference timing (one channel busy)

- A read burst of `b` beats takes `LAT_RD + b` cycles.
- A write burst of `b` beats takes `LAT_WR + b` cycles.
- A descriptor fetch takes `LAT_RD + FETCH_BEATS` cycles, followed by `T_DEC` cycles of decode.
- A chunk of `b` beats takes `(LAT_RD + b) + (LAT_WR + b)` cycles and completes (is written and
  counted) at the end of its write burst.
- The first fetch begins at the instant of the `START` write. Each step follows the previous
  one with no gap.

So a descriptor with chunks of `b_1 .. b_k` beats takes

```
T_desc = (LAT_RD + 4) + T_DEC + sum_i (LAT_RD + LAT_WR + 2 * b_i)   cycles
```

and a chain completes `sum(T_desc)` cycles after `START`.

When failures are detected:

| Failure | Detected |
|---|---|
| `CHAIN_LEN`, `DESC_ALIGN` | at the instant the fetch would begin |
| `DESC_BUSERR` | at the end of the fetch burst (`LAT_RD + 4` cycles) |
| `ZERO_LEN`, `ADDR_ALIGN` | at the end of decode |
| `SRC_BUSERR` | at the end of the failing chunk's read burst |
| `DST_BUSERR` | at the end of the failing chunk's write burst |

### 5.2 Contention (several channels busy)

All channels share one bus master port. A burst holds the bus from request to last beat, and
bursts from different channels never overlap. Arbitration is round-robin: a pointer names the
channel with the highest priority, and priority falls in increasing channel order from there,
wrapping at 3. The pointer is 0 after reset. After a grant to channel `g` it moves to
`(g + 1) mod 4`. All requests raised in the same cycle compete together, including the first
fetch of a `START` accepted in that cycle, so the order in which they were raised within the
cycle does not matter. Decode time (`T_DEC`) does not need the bus.

**Leftover bursts.** A burst cannot be recalled once it is on the bus. When a channel is
aborted, or the block is soft reset, a burst already in flight still holds the bus until its
last beat (at most `max(LAT_RD, LAT_WR) + 16` cycles). Anything that needs the bus next, such
as the first fetch of a new `START`, waits for it. This is bus contention like any other, so
only the models that model contention show it.

How each model treats this:

| Model | Timing |
|---|---|
| RTL | Cycle-accurate by construction. The timing reference under contention |
| SystemC AT | Models bus occupancy and round-robin arbitration per burst |
| SystemC LT | Reference timing per channel, no contention |
| QEMU | Reference timing per channel, no contention |

With one channel busy, all four models are expected to agree on event times: QEMU, LT and AT
exactly, RTL within the register-access latency of its bus interface. Under contention only AT
and RTL are expected to track each other. The cross-check states its tolerance next to every
timing result.

## 6. Reset

Hardware reset and `SOFT_RESET.RST` do the same thing:
- Every channel stops at once. In-flight chunks are treated as in an abort (4.3): not counted,
  destination bytes undefined if the write burst had begun.
- Every register returns to its reset value, including `IRQ_STATUS`, `IRQ_MASK` and the
  `PERF_*` counters. All interrupt lines go low.
- The round-robin pointer returns to channel 0.

## 7. Performance counters

- `PERF_BYTES` (64-bit): total bytes copied by all channels. Grows with each completed chunk.
- `PERF_CYCLES` (64-bit): total busy time of all channels, in cycles. When a channel leaves
  `BUSY` (done, error or abort), the whole number of cycles since its `START` is added. Two
  channels busy for the same 100 cycles add 200.

The two halves are not latched. Read them while idle, or read HI, LO, HI and retry on change.

## 8. Platform integration

On the virtual platform (QEMU `virt`):

| Item | Value |
|---|---|
| Register window | `0x0B00_0000`, size `0x1000` |
| Interrupts | SPI 12..15 (channel `n` is SPI `12 + n`), level-high |
| Device-tree compatible | `"chipsim,dma-1.0"` |
| `#dma-cells` | 1 (channel number) |

The **vector platform** (used by the cross-check on every model) is: RAM at `0x4000_0000`,
128 MiB. Everything outside RAM is a bus error for the DMA master. Vectors that need a faulting
address use the window `0x8000_0000 .. 0x8FFF_FFFF`.

## 9. Fault injection (model feature, not hardware)

Models may offer fault injection for bring-up and recovery tests (QEMU does, as device
properties). It forces a bus error on a chosen kind of access (descriptor fetch, source read,
destination write) with a seeded probability. With injection off, which is the default, the
model must follow this spec exactly. Injection is never used in the cross-check.

## Changelog

- 1.0 (2026-12-04): first version.
- 1.0, clarifications only (2026-12-04): byte order of the `ID` string, unnamed bits are
  RAZ/WI, the high-address-bit rule cannot apply to the head pointer. Found while writing the
  machine-readable register map.
- 1.0, clarifications (2026-12-04), found while writing the RTL: same-instant ordering and
  set-wins for W1C (new 4.4), the in-flight chunk's destination is undefined after abort or
  reset (was "writes nothing", which a real bus cannot guarantee), `BURST` sampling point,
  `LAT_RD`/`LAT_WR` >= 1. Old section 4.4 is now 4.5.
- 1.0, clarification (2026-12-04), found by the cross-check (RTL vs the reference-timing
  models on `s2_2_start_gating`): a leftover burst after abort or reset delays the next
  bus user (5.2).
- 1.0, clarification (2026-12-04), found by the random cross-check (sc-at vs RTL on contended
  vectors): the round-robin pointer rule and same-cycle requests are now spelled out (5.2).
  The text only said "round-robin, starting from channel 0".
