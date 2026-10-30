"""Constrained-random vector generator.

    python -m vectors.gen --seed 1 --count 200 --out build/vectors/random [--profile single]
    python -m vectors.gen --seed 1 --until-covered --max-count 2000 --out build/vectors/random

Every vector is built while the executable spec model runs alongside, op by op, so the
generator always knows which channels are busy and when their next observable events happen.
That is how it stays inside the defined-behaviour envelope of spec 4.4:

- `single` profile: at most one channel busy at a time. Mid-flight reads, aborts, ignored
  writes and soft resets land at least `margin_ns` away from any observable engine event
  (chunk completion, descriptor completion, failure). Expectations are timing-exact.
- `contended` profile: 2..4 channels busy at once on disjoint memory (descriptors included).
  No mid-flight reads, aborts or resets; only timing-independent results are asserted
  (final registers, memory, irq level sequences); PERF_CYCLES is flagged timing-dependent.

Both profiles end idle, issue MR only on settled memory, and keep all times on the 10 ns grid.
Vector i of seed S depends only on (S, i, profile, knobs): any vector can be regenerated alone.
"""

from __future__ import annotations

import argparse
import copy
import json
import random
import sys
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any, Sequence

from vectors.execute import Executor
from vectors.timing_class import classify, engine_active
from vectors.specmodel import (CH_BASE, CH_CTRL, CH_CUR_DESC_HI, CH_CUR_DESC_LO, CH_DESC_COUNT,
                               CH_DESC_HI, CH_DESC_LO, CH_BYTES_DONE, CH_STATUS, CH_STRIDE,
                               CLK_NS, F_IRQ, F_LAST, IRQ_VALID, NUM_CH, PAGE, RAM_BASE, RAM_SIZE,
                               REG_IRQ_MASK, REG_IRQ_STATUS, REG_PERF_BYTES_LO,
                               REG_PERF_CYCLES_LO, REG_SOFT_RESET, Descriptor,
                               Phase, SpecModel, irq_all, irq_desc, irq_done, irq_err)
from vectors.vecfile import ADV, END, MF, MR, MW, P, R, W, WAIT, Op, format_ops

FAULT_BASE = 0x8000_0000
RAM_END = RAM_BASE + RAM_SIZE
ERROR_KINDS = ("none", "desc_buserr", "src_buserr", "dst_buserr", "desc_align", "zero_len",
               "chain_len", "addr_align", "zero_len_and_align")
MR_CHUNK = 4096  # split big memory reads so a triage diff points at a 4 KiB window


def reg(ch: int, off: int) -> int:
    return CH_BASE + ch * CH_STRIDE + off


@dataclass
class Knobs:
    """Weights and probabilities. Override any of them with --knob name=value (JSON value)."""

    episodes: tuple[int, int] = (1, 4)
    chain_len: dict[str, float] = field(default_factory=lambda: {
        "1": 4, "2-4": 4, "5-16": 2, "17-40": 0.5, "256": 0.15})
    length: dict[str, float] = field(default_factory=lambda: {
        "tiny": 2, "beats": 3, "medium": 3, "large": 1})
    burst: list[float] = field(default_factory=lambda: [1, 1, 1, 1.5, 2, 0.5, 0.5, 0.5])
    page_edge_prob: float = 0.3
    error: dict[str, float] = field(default_factory=lambda: {
        "none": 10, "desc_buserr": 1, "src_buserr": 1, "dst_buserr": 1, "desc_align": 1,
        "zero_len": 1, "chain_len": 0.3, "addr_align": 1, "zero_len_and_align": 0.4})
    high_addr_prob: float = 0.2      # bus errors via address bits above 40 instead of the window
    abort_prob: float = 0.15
    soft_reset_prob: float = 0.05
    midflight_prob: float = 0.4
    ignored_write_prob: float = 0.15  # START / DESC_LO while busy, START with ENABLE=0
    stray_abort_prob: float = 0.05    # ABORT on an idle channel
    burst_change_prob: float = 0.1    # BURST change while busy, away from fetches
    overlap_prob: float = 0.08
    prefill_dst_prob: float = 0.5
    desc_irq_flag_prob: float = 0.3
    desc_irq_all_prob: float = 0.2
    mask: dict[str, float] = field(default_factory=lambda: {
        "all": 4, "done_err": 3, "none": 1, "one_group": 2, "random": 2})
    lat_params_prob: float = 0.08
    concurrency: dict[str, float] = field(default_factory=lambda: {"2": 3, "3": 2, "4": 2})
    stagger_prob: float = 0.3         # contended: small gaps between the STARTs
    margin_ns: int = 30
    # single profile: chance to START inside a leftover-burst window (spec 5.2) on purpose. Such
    # a vector moves to the "leftover" timing class (times exact only on reference-timing models)
    leftover_restart_prob: float = 0.0


def weighted(rng: random.Random, table: dict[str, float]) -> str:
    keys = list(table)
    return rng.choices(keys, weights=[table[k] for k in keys])[0]


class Allocator:
    """Hands out disjoint RAM ranges so no two buffers (or channels) ever share memory."""

    def __init__(self, rng: random.Random) -> None:
        self.rng = rng
        self.used: list[tuple[int, int]] = []

    def free(self, lo: int, hi: int) -> bool:
        return all(hi <= a or b <= lo for a, b in self.used)

    def take(self, size: int, page_offset: int = 0) -> int:
        span = (page_offset + size + PAGE - 1) // PAGE * PAGE + PAGE
        for _ in range(1000):
            base = RAM_BASE + self.rng.randrange(0, (RAM_SIZE - span) // PAGE) * PAGE
            if self.free(base, base + span):
                self.used.append((base, base + span))
                return base + page_offset
        raise RuntimeError("RAM allocator exhausted")

    def take_tail(self, size: int) -> int | None:
        """The last `size` bytes of RAM (for buffers that run off its end), if still unused."""
        if not self.free(RAM_END - size, RAM_END):
            return None
        self.used.append((RAM_END - size, RAM_END))
        return RAM_END - size


@dataclass
class Buffer:
    addr: int
    size: int


@dataclass
class Chain:
    head: int
    descs: list[tuple[int, Descriptor]]   # (address, descriptor) actually laid out
    dsts: list[Buffer]                    # destination ranges to read back (RAM part only)
    error: str


class VectorBuilder:
    def __init__(self, rng: random.Random, knobs: Knobs, profile: str) -> None:
        self.rng, self.k, self.profile = rng, knobs, profile
        self.ops: list[Op] = []
        self.timing_dependent: list[int] = []
        self.busy_write_pending = False  # a write was issued while busy in this time step
        params = {"lat_rd": 2, "lat_wr": 2}
        if rng.random() < knobs.lat_params_prob:
            params = {"lat_rd": rng.randint(1, 5), "lat_wr": rng.randint(1, 5)}
        self.params = params
        self.model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
        self.ex = Executor(self.model)
        self.alloc = Allocator(rng)
        if params != {"lat_rd": 2, "lat_wr": 2}:
            for name, value in params.items():
                self.emit(P(name, value))

    # ---- emitting ----
    def emit(self, op: Op) -> None:
        self.ops.append(op)
        self.ex.step(op)

    def write(self, off: int, val: int, comment: str = "") -> None:
        self.model.read_reg(0)  # bring the model up to `now`
        if engine_active(self.model) and self.busy_write_pending:
            # A model with a register bus (the RTL) pays one cycle per write issued while the
            # engine is active: a channel BUSY or a leftover burst still draining (CONTRACT.md
            # time model). One such write per time step keeps every record within one cycle
            # of reference timing, which is what the cross-check tolerance assumes.
            self.advance(CLK_NS)
        if off == REG_IRQ_STATUS:
            if any(t == self.now for t in self.model.irq_set_t.values()):
                # spec 4.4: a W1C at the instant a bit is set does not clear it. Vectors stay
                # off that race so models with register-access latency agree (directed
                # vectors cover the race itself).
                self.advance(CLK_NS)
        active = engine_active(self.model)
        self.emit(W(off, val, comment))
        self.busy_write_pending = self.busy_write_pending or active or engine_active(self.model)

    def read(self, off: int, timing_dependent: bool = False) -> None:
        if timing_dependent:
            self.timing_dependent.append(len(self.ops))
        self.emit(R(off))

    def advance(self, ns: int) -> None:
        assert ns >= 0 and ns % CLK_NS == 0, ns
        if ns:
            self.emit(ADV(ns))
            self.busy_write_pending = False

    @property
    def now(self) -> int:
        return self.model.now

    # ---- data layout ----
    def pick_len(self) -> int:
        kind = weighted(self.rng, self.k.length)
        if kind == "tiny":
            return self.rng.randint(1, 15)
        if kind == "beats":
            return 8 * self.rng.randint(1, 32)
        if kind == "medium":
            return self.rng.randint(16, 1024)
        return self.rng.randint(1025, 12 * 1024)

    def page_offset(self, length: int) -> int:
        if self.rng.random() < self.k.page_edge_prob:
            back = 8 * self.rng.randint(1, min(64, max(1, (length + 7) // 8)))
            return PAGE - back
        return 8 * self.rng.randrange(0, PAGE // 8)

    def chain_length(self) -> int:
        bucket = weighted(self.rng, self.k.chain_len)
        return {"1": 1, "2-4": self.rng.randint(2, 4), "5-16": self.rng.randint(5, 16),
                "17-40": self.rng.randint(17, 40), "256": 256}[bucket]

    def fault_addr(self, aligned: int = 8) -> int:
        """An address that bus-errors: the fault window, just past RAM, or above 40 bits."""
        r = self.rng.random()
        if r < self.k.high_addr_prob:
            bit = self.rng.choice([40, 41, 47, 52, 63])
            return (1 << bit) | (RAM_BASE + aligned * self.rng.randrange(0, 1 << 16))
        if r < 0.6:
            return FAULT_BASE + aligned * self.rng.randrange(0, (0x0FFF_0000) // aligned)
        return RAM_END + aligned * self.rng.randrange(0, 1 << 10)

    def build_chain(self, max_len: int | None = None, allow_chain_len: bool = True) -> Chain:
        """Lay out a chain (data, prefills, descriptors) and plant at most one error in it."""
        rng, k = self.rng, self.k
        error = weighted(rng, k.error)
        if error == "chain_len" and not allow_chain_len:
            error = "none"
        n = rng.choice([257, 1]) if error == "chain_len" else self.chain_length()
        if max_len is not None:
            n = min(n, max_len)
        bad = rng.randrange(n)
        table = self.alloc.take(32 * (n + 1))
        addrs = [table + 32 * i for i in range(n)]
        if n <= 16 and rng.random() < 0.3:  # scattered descriptors
            addrs = [self.alloc.take(32, page_offset=32 * rng.randrange(PAGE // 32))
                     for _ in range(n)]
        head = addrs[0]
        descs: list[tuple[int, Descriptor]] = []
        dsts: list[Buffer] = []
        long_chain = n > 16
        if long_chain:  # short descriptors packed into one source and one destination block
            src_block, dst_block = self.alloc.take(40 * n), self.alloc.take(40 * n)
            self.emit(MF(src_block, 40 * n, rng.getrandbits(32)))
            dsts.append(Buffer(dst_block, 40 * n))
        for i in range(n):
            if i == bad and error in ("desc_buserr", "desc_align"):
                bad_ptr = self.bad_desc_pointer(error, addrs[i], head_register=(i == 0))
                if i == 0:
                    head = bad_ptr
                else:
                    descs[-1][1].next = bad_ptr
                break
            if long_chain:
                length = 8 * rng.randint(1, 4)
                src, dst = src_block + 40 * i, dst_block + 40 * i
            else:
                length = self.pick_len()
                src, dst = self.place_data(length, dsts)
            flags = (F_IRQ if rng.random() < k.desc_irq_flag_prob else 0) | \
                (F_LAST if i == n - 1 else 0)
            d = Descriptor(src, dst, length, flags, addrs[i + 1] if i + 1 < n else 0)
            if i == bad:
                self.inject(error, d, dsts)
            descs.append((addrs[i], d))
        if error == "chain_len" and n == 1:  # self-loop: completes 256 times, then CHAIN_LEN
            descs[0][1].flags &= ~F_LAST
            descs[0][1].next = descs[0][0]
        self.emit_descriptors(descs)
        return Chain(head, descs, dsts, error)

    def place_data(self, length: int, dsts: list[Buffer]) -> tuple[int, int]:
        """Source and destination for one descriptor, maybe overlapping, maybe at a page edge."""
        rng = self.rng
        if rng.random() < self.k.overlap_prob:
            region = self.alloc.take(length + 128, page_offset=self.page_offset(length))
            self.emit(MF(region, length + 128, rng.getrandbits(32)))
            dsts.append(Buffer(region, length + 128))
            src = region + 64
            return src, src + 8 * rng.choice([-8, -2, -1, 1, 2, 8])
        src = self.alloc.take(length + 64, page_offset=self.page_offset(length))
        dst = self.alloc.take(length + 64, page_offset=self.page_offset(length))
        self.emit(MF(src, length, rng.getrandbits(32)))
        if rng.random() < self.k.prefill_dst_prob:
            self.emit(MF(dst, length + 8, rng.getrandbits(32)))
        dsts.append(Buffer(dst, length + 8))
        return src, dst

    def bad_desc_pointer(self, error: str, good: int, head_register: bool) -> int:
        rng = self.rng
        if error == "desc_align":
            return good + 8 * rng.randint(1, 3)
        if head_register:  # CH_DESC_HI holds only bits [39:32]
            return rng.choice([FAULT_BASE + 32 * rng.randrange(1 << 20),
                               RAM_END + 32 * rng.randrange(1 << 10), (1 << 36) | RAM_BASE])
        return self.fault_addr(32)

    def inject(self, error: str, d: Descriptor, dsts: list[Buffer]) -> None:
        """Mutate descriptor d so that it fails with `error`."""
        rng = self.rng
        if error in ("src_buserr", "dst_buserr"):
            partial = d.len > 128 and rng.random() < 0.4
            good = 8 * rng.randint(1, d.len // 8 - 1) if partial else 0
            # the RAM tail is shared by every vector of this kind: claim it or fall back
            partial = partial and self.alloc.take_tail(good) is not None
            if error == "src_buserr":
                d.src = RAM_END - good if partial else self.fault_addr()
                if partial:
                    self.emit(MF(d.src, good, rng.getrandbits(32)))
            else:
                if dsts and dsts[-1].addr == d.dst:  # this descriptor's own readback buffer
                    dsts.pop()
                d.dst = RAM_END - good if partial else self.fault_addr()
                if partial:
                    dsts.append(Buffer(d.dst, good))
        elif error == "zero_len":
            d.len = 0
        elif error == "addr_align":
            if rng.random() < 0.5:
                d.src += rng.randint(1, 7)
            else:
                d.dst += rng.randint(1, 7)
        elif error == "zero_len_and_align":
            d.len = 0
            d.src += rng.randint(1, 7)

    def emit_descriptors(self, descs: list[tuple[int, Descriptor]]) -> None:
        """One MW per run of physically contiguous descriptors."""
        runs: list[tuple[int, bytearray]] = []
        for a, d in sorted(descs, key=lambda x: x[0]):
            if runs and runs[-1][0] + len(runs[-1][1]) == a:
                runs[-1][1].extend(d.pack())
            else:
                runs.append((a, bytearray(d.pack())))
        for a, raw in runs:
            self.emit(MW(a, bytes(raw)))

    # ---- registers ----
    def mask_value(self, channels: list[int]) -> int:
        kind = weighted(self.rng, self.k.mask)
        if kind == "all":
            return IRQ_VALID
        if kind == "none":
            return 0
        if kind == "done_err":
            return sum(irq_done(c) | irq_err(c) for c in channels)
        if kind == "one_group":
            group = self.rng.choice([irq_done, irq_desc, irq_err])
            return sum(group(c) for c in channels)
        return self.rng.getrandbits(32) & IRQ_VALID

    def program(self, ch: int, chain: Chain) -> int:
        """Point channel `ch` at the chain; returns the CH_CTRL value to START it with."""
        self.write(reg(ch, CH_DESC_LO), chain.head & 0xFFFF_FFFF)
        self.write(reg(ch, CH_DESC_HI), chain.head >> 32 & 0xFF)
        burst = self.rng.choices(range(8), weights=self.k.burst)[0]
        ctrl = 1 | burst << 8
        if self.rng.random() < self.k.desc_irq_all_prob:
            ctrl |= 1 << 4
        return ctrl

    def future_events(self, ch: int) -> tuple[list[int], int]:
        """Observable event times of channel `ch` if nothing intervenes, and its end time."""
        clone = copy.deepcopy(self.model)
        clone.observer = None
        times: list[int] = []
        c = clone.ch[ch]
        while c.busy and c.event_t is not None:
            t = c.event_t
            phase = c.phase
            before = (c.bytes_done, c.desc_count, c.busy)
            clone._run_until(t)
            if phase is Phase.WRITE or (c.bytes_done, c.desc_count, c.busy) != before:
                times.append(t)
        return times, (times[-1] if times else self.now)

    def safe_time(self, ch: int, lo: int, hi: int) -> int | None:
        """A time in [lo, hi) on the clock grid, `margin_ns` away from observable events."""
        events, _ = self.future_events(ch)
        m = self.k.margin_ns
        for _ in range(40):
            if hi - lo < CLK_NS:
                return None
            t = lo + CLK_NS * self.rng.randrange(0, (hi - lo) // CLK_NS)
            if all(abs(t - e) >= m for e in events) and t > self.now:
                return t
        return None

    def read_progress(self, ch: int) -> None:
        for off in (CH_STATUS, CH_BYTES_DONE, CH_DESC_COUNT, CH_CUR_DESC_LO):
            if self.rng.random() < 0.7:
                self.read(reg(ch, off))
        if self.rng.random() < 0.4:
            self.read(REG_PERF_BYTES_LO)

    def read_final(self, ch: int, chain: Chain, timing_dependent_cycles: bool) -> None:
        for off in (CH_STATUS, CH_BYTES_DONE, CH_DESC_COUNT, CH_CUR_DESC_LO, CH_CTRL):
            self.read(reg(ch, off))
        if (self.model.ch[ch].cur_desc >> 40) == 0:
            self.read(reg(ch, CH_CUR_DESC_HI))  # above 40 bits is a documented ambiguity
        self.read(REG_IRQ_STATUS)
        self.read(REG_PERF_BYTES_LO)
        self.read(REG_PERF_CYCLES_LO, timing_dependent=timing_dependent_cycles)
        for buf in chain.dsts:
            lo, hi = max(buf.addr, RAM_BASE), min(buf.addr + buf.size, RAM_END)
            for plo, phi in self.defined_pieces(lo, hi):
                for a in range(plo, phi, MR_CHUNK):
                    self.emit(MR(a, min(MR_CHUNK, phi - a)))

    def defined_pieces(self, lo: int, hi: int) -> list[tuple[int, int]]:
        """[lo, hi) minus the bytes an abort or reset left undefined (spec 4.3, 6)."""
        pieces = [(lo, hi)]
        for ua, ub in self.model.undefined:
            pieces = [p for a, b in pieces
                      for p in ((a, min(b, ua)), (max(a, ub), b)) if p[0] < p[1]]
        return pieces

    def w1c(self, channels: list[int]) -> None:
        pending = self.model.irq_status
        choice = self.rng.random()
        if choice < 0.5:
            val = sum(irq_all(c) for c in channels)
        elif choice < 0.8:
            val = pending & self.rng.getrandbits(32)
        else:
            val = self.rng.getrandbits(32)
        self.write(REG_IRQ_STATUS, val)
        if self.rng.random() < 0.5:
            self.read(REG_IRQ_STATUS)

    # ---- episodes ----
    def wait_idle(self, chans: list[int], timeout: int) -> None:
        """Single profile: WAIT on the channel's line when DONE or ERR can raise it (clearing
        DESC bits that wake it early), otherwise ADV past the known end time."""
        for ch in chans:
            for _ in range(1000):
                if not self.model.ch[ch].busy:
                    break
                if self.model.irq_mask & (irq_done(ch) | irq_err(ch)):
                    if self.model.lines() >> ch & 1:
                        # still busy, so a pending bit is a DESC, or the ERR of an ABORT+START
                        self.write(REG_IRQ_STATUS, irq_all(ch))
                    self.emit(WAIT(1 << ch, timeout))
                    self.busy_write_pending = False
                else:
                    _, end = self.future_events(ch)
                    self.advance(max(0, end - self.now) + CLK_NS * self.rng.randint(0, 10))
            assert not self.model.ch[ch].busy, "generator failed to drain a channel"

    def single_episode(self, force_restart: bool = False) -> None:
        """One channel, start to idle. `force_restart` makes its one mid-flight action an
        ABORT+START in a single write (the leftover profile: a restart inside the window)."""
        rng, k = self.rng, self.k
        ch = rng.randrange(NUM_CH)
        if self.model.leftover_window_open():
            # never START while a cut-off burst still holds the bus (5.2): rtl/sc-at would
            # start late. The leftover profile does it on purpose, in one write (below).
            self.advance(self.model.leftover_until - self.now)
        self.write(REG_IRQ_STATUS, irq_all(ch))  # start each episode with a clean line
        if force_restart:
            self.write(REG_IRQ_MASK, irq_done(ch) | irq_err(ch))  # WAIT-driven from the restart
        elif rng.random() < 0.5:
            self.write(REG_IRQ_MASK, self.mask_value([ch]))
        chain = self.build_chain()
        ctrl = self.program(ch, chain)
        if rng.random() < k.ignored_write_prob:
            self.write(reg(ch, CH_CTRL), ctrl & ~1 | 2, "START with ENABLE=0: ignored")
        if rng.random() < k.stray_abort_prob:
            self.write(reg(ch, CH_CTRL), ctrl | 4, "ABORT while idle: ignored")
        self.write(reg(ch, CH_CTRL), ctrl | 2)
        _, end = self.future_events(ch)
        ended = False
        actions = {"read": 5.0, "ignored": k.ignored_write_prob * 10, "burst": k.burst_change_prob * 10,
                   "abort": k.abort_prob * 10, "reset": k.soft_reset_prob * 10,
                   "abort_restart": k.leftover_restart_prob * 10}
        if force_restart:
            actions = {"abort_restart": 1.0}
        for _ in range(1 if force_restart else rng.randint(0, 3)):  # mid-flight, in time order
            if not self.model.ch[ch].busy or (not force_restart and rng.random() > k.midflight_prob):
                break
            t = self.safe_time(ch, self.now + CLK_NS, end)
            if t is None:
                break
            self.advance(t - self.now)
            action = weighted(rng, actions)
            if action == "read":
                self.read_progress(ch)
            elif action == "ignored" and rng.random() < 0.5:
                self.write(reg(ch, CH_CTRL), ctrl | 2, "START while BUSY: ignored")
            elif action == "ignored":
                self.write(reg(ch, CH_DESC_LO), rng.getrandbits(27) << 5, "DESC_LO while BUSY: ignored")
                self.read(reg(ch, CH_DESC_LO))
            elif action == "burst" and self.model.ch[ch].phase is not Phase.FETCH:
                ctrl = ctrl & ~0x700 | rng.randrange(8) << 8
                self.write(reg(ch, CH_CTRL), ctrl, "BURST change: applies from the next fetch")
            elif action == "abort":
                self.write(reg(ch, CH_CTRL), ctrl | 4, f"ABORT in {self.model.ch[ch].phase.value}")
                ended = True
                break
            elif action == "abort_restart" and self.model.irq_mask & (irq_done(ch) | irq_err(ch)):
                # ABORT+START in one write: the restart lands inside the leftover window of the
                # aborted burst (5.2), so rtl/sc-at start it late. One register write, and only
                # WAIT-driven observation afterwards (the vector becomes timing class leftover).
                self.write(reg(ch, CH_CTRL), ctrl | 4 | 2,
                           f"ABORT+START in {self.model.ch[ch].phase.value}")
                break
            elif action == "reset":
                self.write(REG_SOFT_RESET, 1, "SOFT_RESET mid-transfer")
                self.read(reg(ch, CH_STATUS))
                self.read(REG_IRQ_STATUS)
                ended = True
                break
            _, end = self.future_events(ch)
        if not ended:
            self.wait_idle([ch], max(end - self.now, 0) + 100_000)
        self.read_final(ch, chain, timing_dependent_cycles=False)
        ending = weighted(rng, {"w1c": 1.0, "mask_off_then_w1c": 0.2, "reset": k.soft_reset_prob * 4})
        if ending == "mask_off_then_w1c":
            self.write(REG_IRQ_MASK, 0, "mask everything off before clearing")
        if ending == "reset":
            self.write(REG_SOFT_RESET, 1, "SOFT_RESET while idle")
            self.read(REG_IRQ_STATUS)
        else:
            self.w1c([ch])

    def contended_episode(self) -> None:
        rng, k = self.rng, self.k
        n = int(weighted(rng, k.concurrency))
        chans = sorted(rng.sample(range(NUM_CH), n))
        self.write(REG_IRQ_STATUS, IRQ_VALID)
        self.write(REG_IRQ_MASK, sum(irq_done(c) | irq_err(c) for c in chans))
        chains = {}
        ctrls = {}
        for ch in chans:
            chains[ch] = self.build_chain(max_len=8, allow_chain_len=False)
            ctrls[ch] = self.program(ch, chains[ch])
        total = 0
        for ch in chans:
            if rng.random() < k.stagger_prob:
                self.advance(CLK_NS * rng.randint(1, 20))
            self.write(reg(ch, CH_CTRL), ctrls[ch] | 2)
            total += self.future_events(ch)[1] - self.now
        timeout = 4 * total + 100_000
        for ch in chans:  # always WAIT, never ADV: the end time depends on the model's bus
            self.emit(WAIT(1 << ch, timeout))
            self.busy_write_pending = False
        assert not self.model.busy_mask()
        for ch in chans:
            self.read_final(ch, chains[ch], timing_dependent_cycles=True)
        # Under contention the finishing instants differ per model: always step off them
        # before acknowledging, so no model sees a same-instant set (spec 4.4).
        self.advance(CLK_NS)
        self.w1c(chans)

    def build(self) -> list[Op]:
        lo, hi = self.k.episodes
        if self.profile == "leftover":
            # ABORT+START mid-burst (a restart inside the leftover window), then go on
            for _ in range(8):
                self.single_episode(force_restart=True)
                if classify(self.ops + [END()]).leftover_restarts:
                    break
            lo, hi = 0, 1
        for _ in range(self.rng.randint(lo, hi)):
            if self.profile == "contended":
                self.contended_episode()
            else:
                self.single_episode()
        assert not self.model.busy_mask()
        self.emit(END())
        return self.ops


def sidecar_for(ops: list[Op], records: list[dict], profile: str, name: str,
                timing_dependent: list[int], meta: dict[str, Any]) -> dict[str, Any]:
    """Expectations straight from the spec model's results. Contended vectors assert only
    timing-independent observables."""
    td = set(timing_dependent)
    expect: dict[str, dict[str, Any]] = {}
    for r in records:
        if r["k"] == "R" and (profile != "contended" or r["i"] not in td):
            # leftover vectors keep timing-dependent reads: exact on reference-timing models,
            # skipped by the cross-check on contention-modelling ones
            expect[str(r["i"])] = {"k": "R", "val": r["val"], "mask": "0xffffffff"}
        elif r["k"] == "MR":
            expect[str(r["i"])] = {"k": "MR", "hash": r["hash"], **({"hex": r["hex"]} if "hex" in r else {})}
        elif r["k"] == "WAIT":
            e: dict[str, Any] = {"k": "WAIT", "timeout": r["timeout"]}
            if profile != "contended":  # leftover vectors: exact on reference-timing models
                e.update(t=r["t"], lines=r["lines"])
            expect[str(r["i"])] = e
    irq: dict[str, list[list[int]]] = {str(c): [] for c in range(NUM_CH)}
    for r in records:
        if r["k"] == "irq":
            irq[str(r["ch"])].append([r["t"], r["level"]])
    return {"name": name, "title": f"constrained-random ({profile})", "spec": "generated",
            "profile": profile, "source": "python -m vectors.gen", **meta,
            "expect": expect, "irq": irq, "timing_dependent": sorted(td)}


def generate_one(seed: int, index: int, profile: str, knobs: Knobs) -> tuple[str, list[Op], dict]:
    rng = random.Random(f"chipsim:{seed}:{profile}:{index}")
    b = VectorBuilder(rng, knobs, profile)
    ops = b.build()
    name = f"rand_{profile}_s{seed}_{index:05d}"
    from vectors.execute import execute
    records = execute(ops)
    tc = classify(ops)
    meta: dict[str, Any] = {"seed": seed, "index": index, "timing_class": tc.name}
    if tc.leftover_restarts:
        meta["leftover_restarts"] = tc.leftover_restarts
    side = sidecar_for(ops, records, profile, name,
                       sorted(set(b.timing_dependent) | set(tc.timing_dependent)), meta)
    return name, ops, side


def write_vector(out: Path, name: str, ops: list[Op], side: dict) -> Path:
    out.mkdir(parents=True, exist_ok=True)
    header = f"{name}: constrained-random, profile {side['profile']}\n" \
             f"GENERATED by python -m vectors.gen --seed {side['seed']} (index {side['index']})"
    path = out / f"{name}.vec"
    path.write_text(format_ops(ops, header))
    (out / f"{name}.expect.json").write_text(json.dumps(side, indent=1) + "\n")
    return path


def parse_knob(knobs: Knobs, text: str) -> None:
    name, _, value = text.partition("=")
    if not hasattr(knobs, name):
        raise SystemExit(f"unknown knob {name!r}; knobs: {sorted(asdict(knobs))}")
    v = json.loads(value)
    setattr(knobs, name, tuple(v) if isinstance(getattr(knobs, name), tuple) else v)


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--seed", type=int, required=True)
    ap.add_argument("--count", type=int, default=50)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--profile", choices=("single", "contended", "leftover", "mixed"),
                    default="mixed",
                    help="mixed: vector i is contended when i%%4==3, leftover when i%%8==5, "
                         "else single")
    ap.add_argument("--knob", action="append", default=[], help="name=JSON value, e.g. abort_prob=0.5")
    ap.add_argument("--until-covered", action="store_true",
                    help="keep generating until every random-closable coverage bin is hit")
    ap.add_argument("--max-count", type=int, default=2000)
    args = ap.parse_args(argv)
    knobs = Knobs()
    for kv in args.knob:
        parse_knob(knobs, kv)

    from vectors.coverage import Coverage
    cov = Coverage()
    limit = args.max_count if args.until_covered else args.count
    made = 0
    for i in range(limit):
        profile = args.profile if args.profile != "mixed" else \
            ("contended" if i % 4 == 3 else "leftover" if i % 8 == 5 else "single")
        name, ops, side = generate_one(args.seed, i, profile, knobs)
        write_vector(args.out, name, ops, side)
        made += 1
        if args.until_covered:
            cov.add_vector(ops)
            if not cov.missing():
                break
    print(f"wrote {made} vectors to {args.out}")
    if args.until_covered:
        print(cov.table())
        if cov.missing():
            print(f"NOT closed after {made} vectors: {cov.missing()}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
