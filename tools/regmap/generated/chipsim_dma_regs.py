"""ChipSim DMA engine register definitions, spec version 1.0.

GENERATED from spec/chipsim_dma.yaml by tools/regmap. Do not edit by hand.
Regenerate: python -m tools.regmap gen-all
Names match the C header without the CSDMA_ prefix. Stdlib only.
"""
from __future__ import annotations

from typing import NamedTuple

SPEC_VERSION = "1.0"

REG_SIZE = 0x1000  # Size of the register window in bytes
NUM_CH = 4  # Number of channels
MAX_CHAIN = 256  # Maximum descriptors in one chain (more is CHAIN_LEN)
DESC_SIZE = 32  # Descriptor size in bytes
DESC_ALIGN = 32  # Required descriptor address alignment in bytes
ADDR_ALIGN = 8  # Required src and dst alignment in bytes
ADDR_BITS = 40  # Physical address width of the bus master
BUS_BYTES = 8  # Bus master data width in bytes (one beat)
MAX_BURST_LOG2 = 4  # Largest meaningful CH_CTRL.BURST value (16 beats)
PAGE_SIZE = 4096  # A chunk never crosses this boundary on either side

# Global registers
ID = 0x000
VERSION = 0x004
CAPS = 0x008
SOFT_RESET = 0x00C
IRQ_STATUS = 0x010
IRQ_MASK = 0x014
PERF_CYCLES_LO = 0x020
PERF_CYCLES_HI = 0x024
PERF_BYTES_LO = 0x028
PERF_BYTES_HI = 0x02C
ID_VALUE = 0x43534D44  # ASCII "CSMD"
VERSION_VALUE = 0x00010000  # Spec version, major.minor
CAPS_VALUE = 0x08281004  # Capabilities

# VERSION fields
VERSION_MAJOR_SHIFT = 16
VERSION_MAJOR_MASK = 0xFFFF0000
VERSION_MINOR_SHIFT = 0
VERSION_MINOR_MASK = 0x0000FFFF

# CAPS fields
CAPS_NUM_CH_SHIFT = 0
CAPS_NUM_CH_MASK = 0x0000000F
CAPS_MAX_BURST_SHIFT = 8
CAPS_MAX_BURST_MASK = 0x0000FF00
CAPS_ADDR_BITS_SHIFT = 16
CAPS_ADDR_BITS_MASK = 0x00FF0000
CAPS_BUS_BYTES_SHIFT = 24
CAPS_BUS_BYTES_MASK = 0xFF000000
CAPS_VALID_MASK = 0xFFFFFF0F  # implemented bits

# SOFT_RESET fields
SOFT_RESET_RST = 1 << 0
SOFT_RESET_VALID_MASK = 0x00000001  # implemented bits

# IRQ_STATUS fields

def irq_done(ch: int) -> int:
    return 1 << (0 + ch)

IRQ_DONE_SHIFT = 0
IRQ_DONE_MASK = 0x0000000F

def irq_desc(ch: int) -> int:
    return 1 << (8 + ch)

IRQ_DESC_SHIFT = 8
IRQ_DESC_MASK = 0x00000F00

def irq_err(ch: int) -> int:
    return 1 << (16 + ch)

IRQ_ERR_SHIFT = 16
IRQ_ERR_MASK = 0x000F0000

def irq_ch_all(ch: int) -> int:
    return irq_done(ch) | irq_desc(ch) | irq_err(ch)

IRQ_VALID_MASK = 0x000F0F0F  # implemented bits

# Channel registers: channel n at CH_BASE(n)

def ch_base(n: int) -> int:
    return 0x100 + n * 0x40

CH_STRIDE = 0x40
CH_CTRL = 0x00
CH_STATUS = 0x04
CH_DESC_LO = 0x08
CH_DESC_HI = 0x0C
CH_CUR_DESC_LO = 0x10
CH_CUR_DESC_HI = 0x14
CH_BYTES_DONE = 0x18
CH_DESC_COUNT = 0x1C

def ch_reg(n: int, r: int) -> int:
    return ch_base(n) + r


# CH_CTRL fields
CH_CTRL_ENABLE = 1 << 0
CH_CTRL_START = 1 << 1
CH_CTRL_ABORT = 1 << 2
CH_CTRL_DESC_IRQ_ALL = 1 << 4
CH_CTRL_BURST_SHIFT = 8
CH_CTRL_BURST_MASK = 0x00000700
CH_CTRL_VALID_MASK = 0x00000717  # implemented bits
CH_CTRL_RW_MASK = 0x00000711  # bits that read back

# CH_STATUS fields
CH_STATUS_BUSY = 1 << 0
CH_STATUS_DONE = 1 << 1
CH_STATUS_ERROR = 1 << 2
CH_STATUS_ERR_SHIFT = 8
CH_STATUS_ERR_MASK = 0x00000F00
CH_STATUS_VALID_MASK = 0x00000F07  # implemented bits

# CH_DESC_HI fields
CH_DESC_HI_SHIFT = 0
CH_DESC_HI_MASK = 0x000000FF
CH_DESC_HI_VALID_MASK = 0x000000FF  # implemented bits

# CH_STATUS.ERR_CODE values
ERR_NONE = 0  # no error
ERR_DESC_BUSERR = 1  # bus error while fetching a descriptor
ERR_SRC_BUSERR = 2  # bus error while reading source data
ERR_DST_BUSERR = 3  # bus error while writing destination data
ERR_DESC_ALIGN = 4  # descriptor address not 32-byte aligned
ERR_ZERO_LEN = 5  # descriptor len is 0
ERR_CHAIN_LEN = 6  # chain longer than 256 descriptors
ERR_ABORTED = 7  # software wrote ABORT
ERR_ADDR_ALIGN = 8  # descriptor src or dst not 8-byte aligned

# Descriptor layout (little-endian, 32 bytes)
DESC_SRC = 0x00
DESC_DST = 0x08
DESC_LEN = 0x10
DESC_FLAGS = 0x14
DESC_NEXT = 0x18
DESC_F_LAST = 1 << 0
DESC_F_IRQ = 1 << 1

# Timing parameters (docs/REGISTERS.md section 5), in bus clock cycles
CLK_PERIOD_NS = 10  # Bus clock period (100 MHz)
LAT_RD_DEFAULT = 2  # Cycles from a read burst's request to its first beat
LAT_WR_DEFAULT = 2  # Cycles of write-burst overhead (address and response)
T_DEC = 2  # Cycles to decode a fetched descriptor
FETCH_BEATS = 4  # Beats in a descriptor fetch

# Platform integration (QEMU virt)
VIRT_BASE = 0x0B000000  # Register window base address
VIRT_SIZE = 0x1000  # Register window size
VIRT_SPI_BASE = 12  # SPIs 12..15, channel n = base + n, level-high
COMPATIBLE = "chipsim,dma-1.0"  # Device-tree compatible
VIRT_DMA_CELLS = 1  # #dma-cells (channel number)

# Vector platform (cross-check)
VEC_RAM_BASE = 0x40000000  # Vector-platform RAM base
VEC_RAM_SIZE = 0x08000000  # Vector-platform RAM size (128 MiB)
VEC_FAULT_BASE = 0x80000000  # Window guaranteed to bus-error
VEC_FAULT_SIZE = 0x10000000  # Size of the faulting window


class Field(NamedTuple):
    name: str
    lo: int
    width: int
    access: str
    reset: int
    enum: str | None = None

    @property
    def mask(self) -> int:
        return ((1 << self.width) - 1) << self.lo


class Reg(NamedTuple):
    name: str
    offset: int
    access: str
    reset: int
    fields: tuple[Field, ...]


GLOBAL_REGS: tuple[Reg, ...] = (
    Reg('ID', 0x000, 'RO', 0x43534D44, ()),
    Reg('VERSION', 0x004, 'RO', 0x00010000, (
        Field('MAJOR', 16, 16, 'RO', 1),
        Field('MINOR', 0, 16, 'RO', 0),
    )),
    Reg('CAPS', 0x008, 'RO', 0x08281004, (
        Field('NUM_CH', 0, 4, 'RO', 4),
        Field('MAX_BURST', 8, 8, 'RO', 16),
        Field('ADDR_BITS', 16, 8, 'RO', 40),
        Field('BUS_BYTES', 24, 8, 'RO', 8),
    )),
    Reg('SOFT_RESET', 0x00C, 'W1S', 0x00000000, (
        Field('RST', 0, 1, 'W1S', 0),
    )),
    Reg('IRQ_STATUS', 0x010, 'W1C', 0x00000000, (
        Field('DONE', 0, 4, 'W1C', 0),
        Field('DESC', 8, 4, 'W1C', 0),
        Field('ERR', 16, 4, 'W1C', 0),
    )),
    Reg('IRQ_MASK', 0x014, 'RW', 0x00000000, (
        Field('DONE', 0, 4, 'RW', 0),
        Field('DESC', 8, 4, 'RW', 0),
        Field('ERR', 16, 4, 'RW', 0),
    )),
    Reg('PERF_CYCLES_LO', 0x020, 'RO', 0x00000000, ()),
    Reg('PERF_CYCLES_HI', 0x024, 'RO', 0x00000000, ()),
    Reg('PERF_BYTES_LO', 0x028, 'RO', 0x00000000, ()),
    Reg('PERF_BYTES_HI', 0x02C, 'RO', 0x00000000, ()),
)
CHANNEL_REGS: tuple[Reg, ...] = (
    Reg('CH_CTRL', 0x000, 'RW', 0x00000000, (
        Field('ENABLE', 0, 1, 'RW', 0),
        Field('START', 1, 1, 'W1S', 0),
        Field('ABORT', 2, 1, 'W1S', 0),
        Field('DESC_IRQ_ALL', 4, 1, 'RW', 0),
        Field('BURST', 8, 3, 'RW', 0),
    )),
    Reg('CH_STATUS', 0x004, 'RO', 0x00000000, (
        Field('BUSY', 0, 1, 'RO', 0),
        Field('DONE', 1, 1, 'RO', 0),
        Field('ERROR', 2, 1, 'RO', 0),
        Field('ERR_CODE', 8, 4, 'RO', 0, 'ERR_CODE'),
    )),
    Reg('CH_DESC_LO', 0x008, 'RW', 0x00000000, ()),
    Reg('CH_DESC_HI', 0x00C, 'RW', 0x00000000, (
        Field('ADDR', 0, 8, 'RW', 0),
    )),
    Reg('CH_CUR_DESC_LO', 0x010, 'RO', 0x00000000, ()),
    Reg('CH_CUR_DESC_HI', 0x014, 'RO', 0x00000000, ()),
    Reg('CH_BYTES_DONE', 0x018, 'RO', 0x00000000, ()),
    Reg('CH_DESC_COUNT', 0x01C, 'RO', 0x00000000, ()),
)

ERR_CODE_NAMES: dict[int, str] = {
    0: 'NONE',
    1: 'DESC_BUSERR',
    2: 'SRC_BUSERR',
    3: 'DST_BUSERR',
    4: 'DESC_ALIGN',
    5: 'ZERO_LEN',
    6: 'CHAIN_LEN',
    7: 'ABORTED',
    8: 'ADDR_ALIGN',
}


def reg_at(offset: int) -> tuple[int | None, Reg] | None:
    """(channel or None, register) at a window offset, or None if unmapped."""
    for r in GLOBAL_REGS:
        if r.offset == offset:
            return None, r
    if 0x100 <= offset < ch_base(NUM_CH):
        n, rel = divmod(offset - 0x100, CH_STRIDE)
        for r in CHANNEL_REGS:
            if r.offset == rel:
                return n, r
    return None
