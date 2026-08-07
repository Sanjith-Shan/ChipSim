"""The language-neutral symbol table: which names exist and what they are worth.

Naming is decided once, here. The C, SystemVerilog and Python back ends only format these
symbols, so the three outputs cannot disagree about a name or a value.

Rules (stems; C adds the CSDMA_ prefix):
  constants, timing, platform    <NAME>  (timing parameters: <NAME>_DEFAULT)
  register offset                <REG>
  constant register value        <REG>_VALUE
  single-bit field               <stem>          = 1 << bit       (stem = c_name or <REG>_<FIELD>)
  multi-bit field                <stem>_SHIFT, <stem>_MASK
  per-channel field              <stem>(ch) function, plus <stem>_SHIFT, <stem>_MASK
  register with per-channel fields   <REG c_name>_CH_ALL(ch)
  register with reserved bits    <REG c_name>_VALID_MASK
  register mixing RW and other   <REG c_name>_RW_MASK   (the bits that read back)
  enum value                     <ENUM c_prefix>_<VALUE>
  descriptor field offset        DESC_<FIELD>;  flag bits as single-bit fields
Registers declared with same_layout_as emit only their offset.
"""
from __future__ import annotations

from dataclasses import dataclass

from .model import Field, Register, Spec, SpecError


@dataclass(frozen=True)
class Heading:
    text: str


@dataclass(frozen=True)
class Const:
    name: str
    value: int | str
    style: str  # dec | hex | hex32 | off2 | off3 | shift | bit | str
    comment: str = ""


@dataclass(frozen=True)
class Func:
    """A per-channel helper. kind: ch_base, ch_reg, ch_bit, ch_all."""

    name: str
    kind: str
    params: tuple[str, ...]
    args: tuple[int | str, ...] = ()  # ch_base: (base, stride); ch_bit: (lo,); ch_all: stems
    comment: str = ""


Item = Heading | Const | Func


def _field_symbols(f: Field) -> list[Item]:
    if f.width == 32:
        return []
    out: list[Item] = []
    if f.per_channel:
        out.append(Func(f.c_name, "ch_bit", ("ch",), (f.lo,)))
        out.append(Const(f"{f.c_name}_SHIFT", f.lo, "shift"))
        out.append(Const(f"{f.c_name}_MASK", f.mask, "hex32"))
    elif f.width == 1:
        out.append(Const(f.c_name, f.lo, "bit"))
    else:
        out.append(Const(f"{f.c_name}_SHIFT", f.lo, "shift"))
        out.append(Const(f"{f.c_name}_MASK", f.mask, "hex32"))
    return out


def _register_field_symbols(r: Register) -> list[Item]:
    if not r.fields or r.same_layout_as:
        return []
    out: list[Item] = []
    for f in r.fields:
        out += _field_symbols(f)
    per_ch = [f.c_name for f in r.fields if f.per_channel]
    if per_ch:
        out.append(Func(f"{r.c_name}_CH_ALL", "ch_all", ("ch",), tuple(per_ch)))
    if r.field_mask != 0xFFFFFFFF:
        out.append(Const(f"{r.c_name}_VALID_MASK", r.field_mask, "hex32", "implemented bits"))
    if r.mixed_access and r.rw_mask:
        out.append(Const(f"{r.c_name}_RW_MASK", r.rw_mask, "hex32", "bits that read back"))
    return out


def build(spec: Spec) -> list[Item]:
    """Every symbol of the block, in output order. Raises SpecError on a name collision."""
    ch = spec.channels
    items: list[Item] = []
    items += [Const(c.name, c.value, c.fmt, c.description) for c in spec.constants]

    items.append(Heading("Global registers"))
    items += [Const(r.name, r.offset, "off3") for r in spec.registers]
    items += [Const(f"{r.name}_VALUE", r.reset, "hex32", r.description)
              for r in spec.registers if r.constant]
    for r in spec.registers:
        syms = _register_field_symbols(r)
        if syms:
            items.append(Heading(f"{r.name} fields"))
            items += syms

    items.append(Heading(f"Channel registers: channel n at {ch.name}_BASE(n)"))
    items.append(Func(f"{ch.name}_BASE", "ch_base", ("n",), (ch.base, ch.stride)))
    items.append(Const(f"{ch.name}_STRIDE", ch.stride, "off2"))
    items += [Const(r.name, r.offset, "off2") for r in ch.registers]
    items.append(Func(f"{ch.name}_REG", "ch_reg", ("n", "r"), (f"{ch.name}_BASE",)))
    for r in ch.registers:
        syms = _register_field_symbols(r)
        if syms:
            items.append(Heading(f"{r.name} fields"))
            items += syms

    for enum in spec.enums.values():
        users = [f"{r.name}.{f.name}" for r in (*spec.registers, *ch.registers)
                 for f in r.fields if f.enum == enum.name and not r.same_layout_as]
        items.append(Heading(f"{' / '.join(users) or enum.name} values"))
        items += [Const(f"{enum.c_prefix}_{v.name}", v.value, "dec", v.description)
                  for v in enum.values]

    d = spec.descriptor
    items.append(Heading(f"Descriptor layout (little-endian, {d.size} bytes)"))
    items += [Const(f"DESC_{f.name.upper()}", f.offset, "off2") for f in d.fields]
    for f in d.fields:
        for b in f.bits:
            items += _field_symbols(b)

    items.append(Heading("Timing parameters (docs/REGISTERS.md section 5), in bus clock cycles"))
    items += [Const(f"{t.name}_DEFAULT" if t.parameter else t.name, t.value, t.fmt, t.description)
              for t in spec.timing]
    items.append(Heading("Platform integration (QEMU virt)"))
    items += [Const(c.name, c.value, "str" if isinstance(c.value, str) else c.fmt, c.description)
              for c in spec.platform_virt]
    items.append(Heading("Vector platform (cross-check)"))
    items += [Const(c.name, c.value, c.fmt, c.description) for c in spec.platform_vector]

    seen: set[str] = set()
    for it in items:
        if isinstance(it, (Const, Func)):
            if it.name in seen:
                raise SpecError(f"symbol name collision: {it.name}")
            seen.add(it.name)
    return items


def const_values(items: list[Item]) -> dict[str, int | str]:
    """Name -> value for every plain constant (bit style resolves to the mask)."""
    out: dict[str, int | str] = {}
    for it in items:
        if isinstance(it, Const):
            out[it.name] = 1 << int(it.value) if it.style == "bit" else it.value
    return out
