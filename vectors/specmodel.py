"""Executable spec model of the ChipSim DMA engine (docs/REGISTERS.md v1.0).

This is the paper spec made executable, written for readability rather than speed. It models
the reference timing of section 5.1 per channel (no bus contention), event-driven over integer
nanoseconds. Section numbers in comments point at REGISTERS.md.

Same-instant rule (spec 4.4): before any register access at time t, every engine event
scheduled at or before t has already happened. So a chunk that completes at t is visible to
(and survives) an ABORT or a read at t, and a W1C at t cannot clear a bit set at t (set wins).

Leftover bursts (spec 5.2): after an abort or reset, a burst already on the bus still holds it
to its last beat. This model is reference timing, so a later START is NOT delayed here; it only
records when the bus would be free again in `leftover_until`, so vector tools can tell whether
a START lands inside that window (where contention-modelling models start later).

Undefined bytes (spec 4.3, 6): when an abort or reset discards a chunk whose write burst had
begun, its destination range becomes undefined. The model leaves the old bytes in place and
records the range in `undefined`, so vector tools can refuse to read it back (MR).
See docs/bugs/vectors.md for the spec ambiguities this model had to resolve.
"""

from __future__ import annotations

import enum
import struct
from dataclasses import dataclass, field
from typing import Callable, Protocol

from vectors.vecfile import xorshift_bytes

# --- constants (sections 1, 2, 3, 5, 8) -------------------------------------------------------
NUM_CH = 4
CLK_NS = 10
T_DEC = 2
FETCH_BEATS = 4
BUS_BYTES = 8
PAGE = 4096
MAX_CHAIN = 256
ADDR_LIMIT = 1 << 40
RAM_BASE, RAM_SIZE = 0x4000_0000, 0x0800_0000

ID_VALUE, VERSION_VALUE, CAPS_VALUE = 0x43534D44, 0x00010000, 0x08281004
REG_ID, REG_VERSION, REG_CAPS, REG_SOFT_RESET = 0x000, 0x004, 0x008, 0x00C
REG_IRQ_STATUS, REG_IRQ_MASK = 0x010, 0x014
REG_PERF_CYCLES_LO, REG_PERF_CYCLES_HI = 0x020, 0x024
REG_PERF_BYTES_LO, REG_PERF_BYTES_HI = 0x028, 0x02C
CH_BASE, CH_STRIDE = 0x100, 0x40
CH_CTRL, CH_STATUS, CH_DESC_LO, CH_DESC_HI = 0x00, 0x04, 0x08, 0x0C
CH_CUR_DESC_LO, CH_CUR_DESC_HI, CH_BYTES_DONE, CH_DESC_COUNT = 0x10, 0x14, 0x18, 0x1C

CTRL_ENABLE, CTRL_START, CTRL_ABORT, CTRL_DESC_IRQ_ALL = 1 << 0, 1 << 1, 1 << 2, 1 << 4
CTRL_STORED = 0x711  # ENABLE | DESC_IRQ_ALL | BURST[10:8]
IRQ_VALID = 0x000F0F0F
F_LAST, F_IRQ = 1 << 0, 1 << 1
M32, M64 = 0xFFFF_FFFF, 0xFFFF_FFFF_FFFF_FFFF


class Err(enum.IntEnum):
    NONE = 0
    DESC_BUSERR = 1
    SRC_BUSERR = 2
    DST_BUSERR = 3
    DESC_ALIGN = 4
    ZERO_LEN = 5
    CHAIN_LEN = 6
    ABORTED = 7
    ADDR_ALIGN = 8


def irq_done(ch: int) -> int:
    return 1 << ch


def irq_desc(ch: int) -> int:
    return 1 << (8 + ch)


def irq_err(ch: int) -> int:
    return 1 << (16 + ch)


def irq_all(ch: int) -> int:
    return irq_done(ch) | irq_desc(ch) | irq_err(ch)


def chunk_size(s: int, d: int, rem: int, burst: int) -> int:
    """Section 4.1: n = min(B, rem, 4096 - s mod 4096, 4096 - d mod 4096)."""
    b = BUS_BYTES << min(burst, 4)
    return min(b, rem, PAGE - s % PAGE, PAGE - d % PAGE)


def beats(n: int) -> int:
    return (n + BUS_BYTES - 1) // BUS_BYTES


# --- memory (section 8, vector platform) ------------------------------------------------------
class Memory:
    """Sparse vector-platform RAM. Everything outside RAM is a bus error for the DMA master."""

    def __init__(self) -> None:
        self._pages: dict[int, bytearray] = {}

    @staticmethod
    def in_ram(addr: int, n: int) -> bool:
        return RAM_BASE <= addr and addr + n <= RAM_BASE + RAM_SIZE

    @staticmethod
    def bus_ok(addr: int, n: int) -> bool:
        """Section 3: bits above ADDR_BITS make the access a bus error; so does leaving RAM."""
        return addr + n <= ADDR_LIMIT and Memory.in_ram(addr, n)

    def read(self, addr: int, n: int) -> bytes:
        out = bytearray()
        while n > 0:
            page, off = divmod(addr, PAGE)
            take = min(n, PAGE - off)
            buf = self._pages.get(page)
            out += buf[off:off + take] if buf is not None else bytes(take)
            addr, n = addr + take, n - take
        return bytes(out)

    def write(self, addr: int, data: bytes) -> None:
        pos = 0
        while pos < len(data):
            page, off = divmod(addr + pos, PAGE)
            take = min(len(data) - pos, PAGE - off)
            buf = self._pages.setdefault(page, bytearray(PAGE))
            buf[off:off + take] = data[pos:pos + take]
            pos += take

    def fill(self, addr: int, n: int, seed: int) -> None:
        self.write(addr, xorshift_bytes(seed, n))

    def copy(self) -> "Memory":
        m = Memory()
        m._pages = {k: bytearray(v) for k, v in self._pages.items()}
        return m


# --- channel engine state ---------------------------------------------------------------------
class Phase(enum.Enum):
    IDLE = "idle"
    FETCH = "fetch"    # descriptor fetch burst in flight; event = end of fetch
    DECODE = "decode"  # T_DEC; event = end of decode
    READ = "read"      # chunk read burst; event = end of read
    WRITE = "write"    # chunk write burst; event = end of write (chunk completes)


@dataclass
class Descriptor:
    src: int
    dst: int
    len: int
    flags: int
    next: int

    @staticmethod
    def unpack(raw: bytes) -> "Descriptor":
        src, dst, length, flags, nxt = struct.unpack("<QQIIQ", raw)
        return Descriptor(src, dst, length, flags, nxt)

    def pack(self) -> bytes:
        return struct.pack("<QQIIQ", self.src, self.dst, self.len, self.flags, self.next)


@dataclass
class Channel:
    index: int
    # software-visible state (section 2.2)
    ctrl: int = 0
    busy: bool = False
    done: bool = False
    error: bool = False
    err_code: int = 0
    desc_ptr: int = 0
    cur_desc: int = 0
    bytes_done: int = 0
    desc_count: int = 0
    # engine state
    phase: Phase = Phase.IDLE
    event_t: int | None = None
    start_t: int = 0
    burst: int = 0
    desc: Descriptor | None = None
    s: int = 0
    d: int = 0
    rem: int = 0
    chunk_n: int = 0
    chunk_data: bytes = b""
    chunk_tainted: bool = False  # the chunk read bytes that an abort/reset left undefined

    def status(self) -> int:
        return int(self.busy) | int(self.done) << 1 | int(self.error) << 2 | self.err_code << 8


class Observer(Protocol):
    def __call__(self, kind: str, t: int, ch: int | None, info: dict) -> None: ...


@dataclass
class IrqEdge:
    t: int
    ch: int
    level: int


@dataclass
class SpecModel:
    """The DMA block plus vector-platform memory. Drive it with register and memory accesses
    at the current time `now`, and move time with `advance` / `wait`."""

    lat_rd: int = 2
    lat_wr: int = 2
    observer: Observer | None = None
    now: int = 0
    mem: Memory = field(default_factory=Memory)
    irq_log: list[IrqEdge] = field(default_factory=list)

    def __post_init__(self) -> None:
        if self.lat_rd < 1 or self.lat_wr < 1:
            raise ValueError("lat_rd and lat_wr must be >= 1 (spec 5)")
        self.undefined: list[tuple[int, int]] = []
        self.leftover_until = 0  # bus busy with a cut-off burst until this instant (spec 5.2)
        self._reset_block()
        self._lines = 0

    # ---- reset (section 6) ----
    def _reset_block(self) -> None:
        self.ch = [Channel(n) for n in range(NUM_CH)]
        self.irq_status = 0
        self.irq_set_t: dict[int, int] = {}  # IRQ_STATUS bit -> last instant hardware set it
        self.irq_mask = 0
        self.perf_cycles = 0
        self.perf_bytes = 0

    # ---- observation helpers ----
    def _note(self, kind: str, t: int, ch: int | None = None, **info: object) -> None:
        if self.observer is not None:
            self.observer(kind, t, ch, info)

    def lines(self) -> int:
        """Section 2.1 interrupt line equation, bit n = line of channel n."""
        pending = self.irq_status & self.irq_mask
        return sum(1 << n for n in range(NUM_CH) if pending & irq_all(n))

    def _update_irq(self, t: int) -> None:
        new = self.lines()
        changed = new ^ self._lines
        for n in range(NUM_CH):
            if changed >> n & 1:
                self.irq_log.append(IrqEdge(t, n, new >> n & 1))
        self._lines = new

    def _set_irq(self, bit: int, t: int) -> None:
        self.irq_status |= bit
        self.irq_set_t[bit] = t

    # ---- undefined destination bytes (spec 4.3, 6) ----
    def _mark_defined(self, lo: int, hi: int) -> None:
        out: list[tuple[int, int]] = []
        for a, b in self.undefined:
            if b <= lo or hi <= a:
                out.append((a, b))
            else:
                if a < lo:
                    out.append((a, lo))
                if hi < b:
                    out.append((hi, b))
        self.undefined = out

    def undefined_overlap(self, addr: int, n: int) -> list[tuple[int, int]]:
        return [(a, b) for a, b in self.undefined if a < addr + n and addr < b]

    def _discard_in_flight(self, c: Channel) -> None:
        """Abort or reset cuts channel c off: its in-flight chunk's destination becomes undefined
        if the write burst had begun (4.3), and a burst on the bus holds it to its end (5.2)."""
        if c.phase is Phase.WRITE and c.chunk_n:
            self.undefined.append((c.d, c.d + c.chunk_n))
        if c.phase in (Phase.FETCH, Phase.READ, Phase.WRITE) and c.event_t is not None:
            self.leftover_until = max(self.leftover_until, c.event_t)

    def leftover_window_open(self) -> bool:
        """True while a cut-off burst would still hold the bus (spec 5.2 "Leftover bursts")."""
        return self.now < self.leftover_until

    def busy_mask(self) -> int:
        return sum(1 << c.index for c in self.ch if c.busy)

    def next_event_time(self) -> int | None:
        times = [c.event_t for c in self.ch if c.event_t is not None]
        return min(times) if times else None

    # ---- time ----
    def _run_until(self, t: int) -> None:
        """Process every engine event at or before t, earliest first (ties: lowest channel)."""
        while True:
            due = [c for c in self.ch if c.event_t is not None and c.event_t <= t]
            if not due:
                return
            c = min(due, key=lambda c: (c.event_t, c.index))
            et = c.event_t
            assert et is not None
            self._step(c, et)
            self._update_irq(et)

    def advance(self, ns: int) -> None:
        self._run_until(self.now + ns)
        self.now += ns

    def wait(self, mask: int, timeout_ns: int) -> tuple[int, int, bool]:
        """Advance until a line in `mask` is high or `timeout_ns` elapses.
        Returns (time, lines, timed_out)."""
        self._run_until(self.now)
        deadline = self.now + timeout_ns
        while not self.lines() & mask:
            nxt = self.next_event_time()
            if nxt is None or nxt > deadline:
                self.now = deadline
                return self.now, self.lines(), True
            self._run_until(nxt)
            self.now = nxt
        return self.now, self.lines(), False

    # ---- engine: section 4.2 chain walk with 5.1 reference timing ----
    def _start(self, c: Channel, t: int) -> None:
        c.busy, c.done, c.error, c.err_code = True, False, False, 0
        c.bytes_done = c.desc_count = 0
        c.cur_desc = c.desc_ptr
        c.start_t = t
        self._note("start", t, c.index, head=c.desc_ptr, burst=c.ctrl >> 8 & 7,
                   busy_mask=self.busy_mask())
        self._begin_fetch(c, t)

    def _begin_fetch(self, c: Channel, t: int) -> None:
        c.cur_desc &= M64
        if c.desc_count >= MAX_CHAIN:
            return self._fail(c, Err.CHAIN_LEN, t)
        if c.cur_desc % 32:
            return self._fail(c, Err.DESC_ALIGN, t)
        c.burst = c.ctrl >> 8 & 7  # sampled when the fetch begins (see docs/bugs/vectors.md)
        c.phase, c.event_t = Phase.FETCH, t + (self.lat_rd + FETCH_BEATS) * CLK_NS
        self._note("fetch", t, c.index, addr=c.cur_desc, burst=c.burst)

    def _begin_chunk(self, c: Channel, t: int) -> None:
        c.chunk_n = chunk_size(c.s, c.d, c.rem, c.burst)
        c.phase, c.event_t = Phase.READ, t + (self.lat_rd + beats(c.chunk_n)) * CLK_NS
        self._note("chunk", t, c.index, s=c.s, d=c.d, n=c.chunk_n, rem=c.rem, burst=c.burst)

    def _step(self, c: Channel, t: int) -> None:
        if c.phase is Phase.FETCH:
            if not Memory.bus_ok(c.cur_desc, 32):
                return self._fail(c, Err.DESC_BUSERR, t)
            c.desc = Descriptor.unpack(self.mem.read(c.cur_desc, 32))
            c.phase, c.event_t = Phase.DECODE, t + T_DEC * CLK_NS
        elif c.phase is Phase.DECODE:
            assert c.desc is not None
            if c.desc.len == 0:
                return self._fail(c, Err.ZERO_LEN, t)
            if c.desc.src % 8 or c.desc.dst % 8:
                return self._fail(c, Err.ADDR_ALIGN, t)
            c.s, c.d, c.rem = c.desc.src, c.desc.dst, c.desc.len
            self._note("desc", t, c.index, src=c.desc.src, dst=c.desc.dst, len=c.desc.len,
                       flags=c.desc.flags)
            self._begin_chunk(c, t)
        elif c.phase is Phase.READ:
            if not Memory.bus_ok(c.s, c.chunk_n):
                return self._fail(c, Err.SRC_BUSERR, t)
            c.chunk_data = self.mem.read(c.s, c.chunk_n)
            c.chunk_tainted = bool(self.undefined_overlap(c.s, c.chunk_n))
            c.phase, c.event_t = Phase.WRITE, t + (self.lat_wr + beats(c.chunk_n)) * CLK_NS
        elif c.phase is Phase.WRITE:
            if not Memory.bus_ok(c.d, c.chunk_n):
                return self._fail(c, Err.DST_BUSERR, t)
            self._complete_chunk(c, t)
        else:  # pragma: no cover - IDLE channels have no event
            raise AssertionError("event on idle channel")

    def _complete_chunk(self, c: Channel, t: int) -> None:
        n = c.chunk_n
        self.mem.write(c.d, c.chunk_data)
        self._mark_defined(c.d, c.d + n)
        if c.chunk_tainted:  # copying undefined bytes gives undefined bytes
            self.undefined.append((c.d, c.d + n))
        c.bytes_done = (c.bytes_done + n) & M32
        self.perf_bytes = (self.perf_bytes + n) & M64
        c.s, c.d, c.rem = c.s + n, c.d + n, c.rem - n
        self._note("chunk_done", t, c.index, n=n)
        if c.rem > 0:
            return self._begin_chunk(c, t)
        assert c.desc is not None
        c.desc_count += 1
        desc_irq = bool(c.desc.flags & F_IRQ or c.ctrl & CTRL_DESC_IRQ_ALL)
        if desc_irq:
            self._set_irq(irq_desc(c.index), t)
        last = bool(c.desc.flags & F_LAST)
        self._note("desc_done", t, c.index, count=c.desc_count, irq_flag=bool(c.desc.flags & F_IRQ),
                   irq_all=bool(c.ctrl & CTRL_DESC_IRQ_ALL), last=last)
        if last:
            self._leave_busy(c, t)
            c.done = True
            self._set_irq(irq_done(c.index), t)
            self._note("done", t, c.index, count=c.desc_count, desc_irq=desc_irq)
        else:
            c.cur_desc = c.desc.next
            self._begin_fetch(c, t)

    def _leave_busy(self, c: Channel, t: int) -> None:
        c.busy = False
        c.phase, c.event_t = Phase.IDLE, None
        c.chunk_data = b""
        self.perf_cycles = (self.perf_cycles + (t - c.start_t) // CLK_NS) & M64  # section 7

    def _fail(self, c: Channel, code: Err, t: int) -> None:
        phase = c.phase
        self._leave_busy(c, t)
        c.error, c.err_code = True, int(code)
        self._set_irq(irq_err(c.index), t)
        self._note("error", t, c.index, code=int(code), phase=phase.value,
                   bytes_done=c.bytes_done, count=c.desc_count)

    # ---- register interface (section 2) ----
    def read_reg(self, off: int) -> int:
        self._run_until(self.now)
        if off >= CH_BASE and off < CH_BASE + NUM_CH * CH_STRIDE:
            return self._read_ch(self.ch[(off - CH_BASE) // CH_STRIDE], (off - CH_BASE) % CH_STRIDE)
        return {
            REG_ID: ID_VALUE,
            REG_VERSION: VERSION_VALUE,
            REG_CAPS: CAPS_VALUE,
            REG_IRQ_STATUS: self.irq_status,
            REG_IRQ_MASK: self.irq_mask,
            REG_PERF_CYCLES_LO: self.perf_cycles & M32,
            REG_PERF_CYCLES_HI: self.perf_cycles >> 32,
            REG_PERF_BYTES_LO: self.perf_bytes & M32,
            REG_PERF_BYTES_HI: self.perf_bytes >> 32,
        }.get(off, 0)  # SOFT_RESET reads 0; unlisted offsets are RAZ

    @staticmethod
    def _read_ch(c: Channel, reg: int) -> int:
        return {
            CH_CTRL: c.ctrl,
            CH_STATUS: c.status(),
            CH_DESC_LO: c.desc_ptr & M32,
            CH_DESC_HI: c.desc_ptr >> 32,
            CH_CUR_DESC_LO: c.cur_desc & M32,
            CH_CUR_DESC_HI: c.cur_desc >> 32 & M32,
            CH_BYTES_DONE: c.bytes_done,
            CH_DESC_COUNT: c.desc_count,
        }.get(reg, 0)

    def write_reg(self, off: int, val: int) -> None:
        self._run_until(self.now)
        val &= M32
        t = self.now
        if CH_BASE <= off < CH_BASE + NUM_CH * CH_STRIDE:
            self._write_ch(self.ch[(off - CH_BASE) // CH_STRIDE], (off - CH_BASE) % CH_STRIDE, val)
        elif off == REG_SOFT_RESET and val & 1:
            self._note("soft_reset", t, None, busy_mask=self.busy_mask())
            for c in self.ch:
                self._discard_in_flight(c)
            self._reset_block()
        elif off == REG_IRQ_STATUS:
            before = self.irq_status
            # spec 4.4: set wins over clear for bits the hardware set at this same instant
            set_now = sum(b for b, bt in self.irq_set_t.items() if bt == t)
            self.irq_status &= ~(val & IRQ_VALID & ~set_now)
            self._note("w1c", t, None, val=val & IRQ_VALID, pending=before)
        elif off == REG_IRQ_MASK:
            self.irq_mask = val & IRQ_VALID
            self._note("mask", t, None, val=self.irq_mask)
        self._update_irq(t)

    def _write_ch(self, c: Channel, reg: int, val: int) -> None:
        t = self.now
        if reg == CH_CTRL:
            # Section 2.2: store ENABLE/DESC_IRQ_ALL/BURST, then evaluate ABORT, then START.
            c.ctrl = val & CTRL_STORED
            if val & CTRL_ABORT:
                if c.busy:
                    self._note("abort", t, c.index, phase=c.phase.value, event_t=c.event_t,
                               bytes_done=c.bytes_done)
                    self._discard_in_flight(c)
                    self._fail(c, Err.ABORTED, t)
                else:
                    self._note("abort_ignored", t, c.index)
            if val & CTRL_START:
                if c.ctrl & CTRL_ENABLE and not c.busy:
                    self._start(c, t)
                else:
                    self._note("start_ignored", t, c.index,
                               reason="busy" if c.busy else "disabled")
        elif reg in (CH_DESC_LO, CH_DESC_HI):
            if c.busy:
                self._note("desc_ptr_ignored", t, c.index)
                return
            if reg == CH_DESC_LO:
                c.desc_ptr = (c.desc_ptr & ~M32) | val
            else:
                c.desc_ptr = (c.desc_ptr & M32) | (val & 0xFF) << 32
        # every other channel offset is RO or RAZ/WI

    # ---- memory interface used by vector ops (zero time, no checks: platform RAM only) ----
    def mem_write(self, addr: int, data: bytes) -> None:
        self._run_until(self.now)
        self.mem.write(addr, data)
        self._mark_defined(addr, addr + len(data))

    def mem_fill(self, addr: int, n: int, seed: int) -> None:
        self._run_until(self.now)
        self.mem.fill(addr, n, seed)
        self._mark_defined(addr, addr + n)

    def mem_read(self, addr: int, n: int) -> bytes:
        self._run_until(self.now)
        return self.mem.read(addr, n)


ModelFactory = Callable[..., SpecModel]
