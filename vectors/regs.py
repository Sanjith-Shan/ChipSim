"""Register names, offsets and fields for vector authoring and triage decoding.

Taken from the generated `tools.regmap` module (built from spec/chipsim_dma.yaml), with a small
local fallback table so the vector tools still work without it; a test keeps the two equal.
"""

from __future__ import annotations

from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Any, Mapping

REPO = Path(__file__).resolve().parent.parent


@dataclass(frozen=True)
class Field:
    name: str
    lsb: int
    width: int
    enum: Mapping[str, int] | None = None

    @property
    def mask(self) -> int:
        return ((1 << self.width) - 1) << self.lsb

    def get(self, value: int) -> int:
        return (value >> self.lsb) & ((1 << self.width) - 1)

    def put(self, value: int) -> int:
        if value >> self.width:
            raise ValueError(f"value {value:#x} does not fit field {self.name} ({self.width} bits)")
        return value << self.lsb


@dataclass(frozen=True)
class Register:
    name: str  # full name, e.g. "IRQ_STATUS" or "CH1.CH_CTRL"
    offset: int
    access: str
    reset: int
    fields: tuple[Field, ...] = ()
    channel: int | None = None

    def field(self, name: str) -> Field:
        for f in self.fields:
            if f.name == name.upper():
                return f
        raise KeyError(f"{self.name} has no field {name!r} (fields: {[f.name for f in self.fields]})")

    def decode(self, value: int) -> str:
        if not self.fields:
            return f"{self.name}={value:#010x}"
        parts = []
        for f in self.fields:
            v = f.get(value)
            if f.enum:
                names = {n: k for k, n in f.enum.items()}
                parts.append(f"{f.name}={names.get(v, v)}")
            else:
                parts.append(f"{f.name}={v:#x}" if f.width > 1 else f"{f.name}={v}")
        return f"{self.name}={value:#010x} {{{', '.join(parts)}}}"


def _bits(spec: int | str) -> tuple[int, int]:
    if isinstance(spec, int):
        return spec, 1
    hi, lo = (int(x) for x in str(spec).split(":"))
    return lo, hi - lo + 1


@dataclass(frozen=True)
class RegMap:
    regs: Mapping[str, Register]
    by_offset: Mapping[int, Register]
    err_codes: Mapping[str, int]


# Fallback register table (REGISTERS.md 2.1, 2.2), used only when tools.regmap is not
# importable. vectors/tests/test_vecfile_regs.py checks it against tools.regmap and the header.
_ERR_CODES = {"NONE": 0, "DESC_BUSERR": 1, "SRC_BUSERR": 2, "DST_BUSERR": 3, "DESC_ALIGN": 4,
              "ZERO_LEN": 5, "CHAIN_LEN": 6, "ABORTED": 7, "ADDR_ALIGN": 8}
_FieldSpec = list[tuple[str, int | str]]
_IRQ_FIELDS: _FieldSpec = [("DONE", "3:0"), ("DESC", "11:8"), ("ERR", "19:16")]
_GLOBAL: list[tuple[str, int, str, int, _FieldSpec]] = [
    ("ID", 0x000, "RO", 0x43534D44, []),
    ("VERSION", 0x004, "RO", 0x00010000, [("MAJOR", "31:16"), ("MINOR", "15:0")]),
    ("CAPS", 0x008, "RO", 0x08281004,
     [("NUM_CH", "3:0"), ("MAX_BURST", "15:8"), ("ADDR_BITS", "23:16"), ("BUS_BYTES", "31:24")]),
    ("SOFT_RESET", 0x00C, "W1S", 0, [("RST", 0)]),
    ("IRQ_STATUS", 0x010, "W1C", 0, _IRQ_FIELDS),
    ("IRQ_MASK", 0x014, "RW", 0, _IRQ_FIELDS),
    ("PERF_CYCLES_LO", 0x020, "RO", 0, []),
    ("PERF_CYCLES_HI", 0x024, "RO", 0, []),
    ("PERF_BYTES_LO", 0x028, "RO", 0, []),
    ("PERF_BYTES_HI", 0x02C, "RO", 0, []),
]
_CHANNEL: list[tuple[str, int, str, int, _FieldSpec]] = [
    ("CH_CTRL", 0x00, "RW", 0,
     [("ENABLE", 0), ("START", 1), ("ABORT", 2), ("DESC_IRQ_ALL", 4), ("BURST", "10:8")]),
    ("CH_STATUS", 0x04, "RO", 0, [("BUSY", 0), ("DONE", 1), ("ERROR", 2), ("ERR_CODE", "11:8")]),
    ("CH_DESC_LO", 0x08, "RW", 0, []),
    ("CH_DESC_HI", 0x0C, "RW", 0, [("ADDR", "7:0")]),
    ("CH_CUR_DESC_LO", 0x10, "RO", 0, []),
    ("CH_CUR_DESC_HI", 0x14, "RO", 0, []),
    ("CH_BYTES_DONE", 0x18, "RO", 0, []),
    ("CH_DESC_COUNT", 0x1C, "RO", 0, []),
]
CH_BASE, CH_STRIDE, NUM_CH = 0x100, 0x40, 4


def _from_tools_regmap() -> RegMap | None:
    """Build the map from the generated `tools.regmap` module, when it is importable."""
    try:
        from tools.regmap import regs as gen  # generated from spec/chipsim_dma.yaml
    except ImportError:
        return None
    err_codes = {name: code for code, name in gen.ERR_CODE_NAMES.items()}

    def fields(fs: tuple) -> tuple[Field, ...]:
        return tuple(Field(f.name, f.lo, f.width, err_codes if f.enum == "ERR_CODE" else None)
                     for f in fs)

    regs: dict[str, Register] = {}
    for r in gen.GLOBAL_REGS:
        regs[r.name] = Register(r.name, r.offset, r.access, r.reset, fields(r.fields))
    for n in range(gen.NUM_CH):
        for r in gen.CHANNEL_REGS:
            full = f"CH{n}.{r.name}"
            regs[full] = Register(full, gen.ch_base(n) + r.offset, r.access, r.reset,
                                  fields(r.fields), n)
    return RegMap(regs, {r.offset: r for r in regs.values()}, err_codes)


def _from_local_table() -> RegMap:
    def fields(spec: _FieldSpec) -> tuple[Field, ...]:
        out = []
        for name, bits in spec:
            lsb, width = _bits(bits)
            out.append(Field(name, lsb, width, _ERR_CODES if name == "ERR_CODE" else None))
        return tuple(out)

    regs: dict[str, Register] = {}
    for name, off, access, reset, fl in _GLOBAL:
        regs[name] = Register(name, off, access, reset, fields(fl))
    for n in range(NUM_CH):
        for name, off, access, reset, fl in _CHANNEL:
            full = f"CH{n}.{name}"
            regs[full] = Register(full, CH_BASE + n * CH_STRIDE + off, access, reset, fields(fl), n)
    return RegMap(regs, {r.offset: r for r in regs.values()}, _ERR_CODES)


@lru_cache(maxsize=1)
def regmap() -> RegMap:
    """The generated `tools.regmap` module when present, else the local fallback table."""
    return _from_tools_regmap() or _from_local_table()


def lookup(name: str) -> Register:
    """Find a register by name: `IRQ_MASK`, `CH1.CH_CTRL`, `ch1.ctrl` all work."""
    regs = regmap().regs
    key = name.strip().upper()
    if key in regs:
        return regs[key]
    if "." in key:
        ch, reg = key.split(".", 1)
        alt = f"{ch}.CH_{reg}"
        if alt in regs:
            return regs[alt]
    raise KeyError(f"unknown register {name!r}")


def offset(name: str) -> int:
    return lookup(name).offset


def err_code(value: int | str) -> int:
    if isinstance(value, int):
        return value
    return regmap().err_codes[value.upper()]


def field_value(reg: Register, fname: str, value: Any) -> int:
    """Normalise a field value from YAML: ints, enum names, booleans, or channel lists for the
    per-channel IRQ groups (`DONE: [0, 2]` means bits 0 and 2 of the DONE group)."""
    f = reg.field(fname)
    if isinstance(value, bool):
        return int(value)
    if isinstance(value, str):
        if f.enum and value.upper() in f.enum:
            return f.enum[value.upper()]
        return int(value, 0)
    if isinstance(value, (list, tuple)):
        return sum(1 << int(ch) for ch in value)
    return int(value)


def encode(reg: Register, fields: Mapping[str, Any]) -> tuple[int, int]:
    """Field dict -> (value, mask of the named fields)."""
    value = mask = 0
    for fname, v in fields.items():
        f = reg.field(fname)
        value |= f.put(field_value(reg, fname, v))
        mask |= f.mask
    return value, mask


def decode(off: int, value: int) -> str:
    reg = regmap().by_offset.get(off)
    if reg is None:
        return f"<unlisted {off:#05x}, RAZ/WI>={value:#010x}"
    return reg.decode(value)


def name_of(off: int) -> str:
    reg = regmap().by_offset.get(off)
    return reg.name if reg else f"<unlisted {off:#05x}>"
