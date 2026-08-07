"""Load and validate spec/chipsim_dma.yaml into a typed, immutable model.

Everything downstream (generators, doc checker, decoder) works on these dataclasses, never on
raw YAML. Validation is strict: any inconsistency raises SpecError with a message that names the
offending register or field.
"""
from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import yaml

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SPEC = REPO_ROOT / "spec" / "chipsim_dma.yaml"

ACCESS_TYPES = ("RO", "RW", "W1C", "W1S")
_NAME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9_]*$")
_BITS_RE = re.compile(r"^\s*(\d+)\s*:\s*(\d+)\s*$")


class SpecError(ValueError):
    """The register description is malformed or inconsistent."""


@dataclass(frozen=True)
class Constant:
    name: str
    value: int | str
    description: str
    fmt: str = "dec"  # "dec" | "hex" (ignored for strings)
    parameter: bool = False  # timing: model parameter, C name gets _DEFAULT


@dataclass(frozen=True)
class EnumValue:
    name: str
    value: int
    description: str


@dataclass(frozen=True)
class Enum:
    name: str
    c_prefix: str
    width: int
    values: tuple[EnumValue, ...]

    def name_of(self, value: int) -> str | None:
        return next((v.name for v in self.values if v.value == value), None)


@dataclass(frozen=True)
class Field:
    name: str
    lo: int
    hi: int
    access: str
    reset: int
    description: str
    c_name: str  # C macro stem after the block prefix, e.g. CH_STATUS_ERR
    enum: str | None = None
    per_channel: bool = False

    @property
    def width(self) -> int:
        return self.hi - self.lo + 1

    @property
    def mask(self) -> int:
        return ((1 << self.width) - 1) << self.lo

    def extract(self, value: int) -> int:
        return (value & self.mask) >> self.lo

    @property
    def bits_text(self) -> str:
        return f"[{self.hi}:{self.lo}]" if self.width > 1 else f"[{self.lo}]"


@dataclass(frozen=True)
class Register:
    name: str
    offset: int  # absolute for globals, relative to the channel base for channel registers
    access: str
    reset: int
    description: str
    c_name: str
    fields: tuple[Field, ...] = ()
    constant: bool = False
    same_layout_as: str | None = None

    @property
    def field_mask(self) -> int:
        mask = 0
        for f in self.fields:
            mask |= f.mask
        return mask

    @property
    def rw_mask(self) -> int:
        mask = 0
        for f in self.fields:
            if f.access == "RW":
                mask |= f.mask
        return mask

    @property
    def mixed_access(self) -> bool:
        return len({f.access for f in self.fields}) > 1

    def field(self, name: str) -> Field:
        for f in self.fields:
            if f.name == name:
                return f
        raise KeyError(f"{self.name} has no field {name}")


@dataclass(frozen=True)
class Channels:
    name: str  # instance prefix, CH -> CH0..CH3
    base: int
    stride: int
    count: int
    registers: tuple[Register, ...]

    def base_of(self, n: int) -> int:
        return self.base + n * self.stride


@dataclass(frozen=True)
class DescField:
    name: str
    offset: int
    size: int
    description: str
    bits: tuple[Field, ...] = ()


@dataclass(frozen=True)
class Descriptor:
    size: int
    align: int
    fields: tuple[DescField, ...]


@dataclass(frozen=True)
class Block:
    name: str
    title: str
    spec_version: str
    c_prefix: str
    reg_width: int
    window_size: int


@dataclass(frozen=True)
class Spec:
    block: Block
    constants: tuple[Constant, ...]
    registers: tuple[Register, ...]
    channels: Channels
    enums: dict[str, Enum]
    descriptor: Descriptor
    timing: tuple[Constant, ...]
    platform_virt: tuple[Constant, ...]
    platform_vector: tuple[Constant, ...]
    source: Path = field(default=DEFAULT_SPEC, compare=False)

    def constant(self, name: str) -> int | str:
        for c in (*self.constants, *self.timing, *self.platform_virt, *self.platform_vector):
            if c.name == name:
                return c.value
        raise KeyError(name)

    def global_register(self, name: str) -> Register:
        for r in self.registers:
            if r.name == name:
                return r
        raise KeyError(name)

    def channel_register(self, name: str) -> Register:
        for r in self.channels.registers:
            if r.name == name:
                return r
        raise KeyError(name)


# --------------------------------------------------------------------------------------------
# Parsing helpers. Each takes a raw mapping and a context string used in error messages.


def _req(raw: dict[str, Any], key: str, ctx: str) -> Any:
    if not isinstance(raw, dict):
        raise SpecError(f"{ctx}: expected a mapping, got {type(raw).__name__}")
    if key not in raw:
        raise SpecError(f"{ctx}: missing required key '{key}'")
    return raw[key]


def _check_keys(raw: dict[str, Any], allowed: set[str], ctx: str) -> None:
    unknown = set(raw) - allowed
    if unknown:
        raise SpecError(f"{ctx}: unknown key(s) {sorted(unknown)}; allowed: {sorted(allowed)}")


def _int(value: Any, ctx: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise SpecError(f"{ctx}: expected an integer, got {value!r}")
    if value < 0:
        raise SpecError(f"{ctx}: must be non-negative, got {value}")
    return value


def _name(value: Any, ctx: str) -> str:
    if not isinstance(value, str) or not _NAME_RE.match(value):
        raise SpecError(f"{ctx}: invalid name {value!r} (letters, digits, underscore)")
    return value


def _text(value: Any, ctx: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise SpecError(f"{ctx}: description must be a non-empty string")
    if "\n" in value.strip():
        raise SpecError(f"{ctx}: description must be one line")
    return value.strip()


def _access(value: Any, ctx: str) -> str:
    if value not in ACCESS_TYPES:
        raise SpecError(f"{ctx}: access {value!r} is not one of {', '.join(ACCESS_TYPES)}")
    return value


def _bits(value: Any, width: int, ctx: str) -> tuple[int, int]:
    """Parse "hi:lo" or a single bit index into (hi, lo), bounded by width."""
    if isinstance(value, bool):
        raise SpecError(f"{ctx}: bad bit range {value!r}")
    if isinstance(value, int):
        hi = lo = value
    elif isinstance(value, str) and (m := _BITS_RE.match(value)):
        hi, lo = int(m.group(1)), int(m.group(2))
    elif isinstance(value, str) and value.strip().isdigit():
        hi = lo = int(value)
    else:
        raise SpecError(f"{ctx}: bad bit range {value!r}, expected \"hi:lo\" or a bit index")
    if hi < lo:
        raise SpecError(f"{ctx}: bit range [{hi}:{lo}] has hi < lo")
    if hi >= width:
        hint = " (an unquoted hi:lo is read by YAML as a base-60 number; quote it)" if hi > 64 else ""
        raise SpecError(f"{ctx}: bits [{hi}:{lo}] fall outside the {width}-bit register{hint}")
    return hi, lo


def _parse_constant(raw: dict[str, Any], ctx: str, allow_parameter: bool = False) -> Constant:
    keys = {"name", "value", "description", "format"} | ({"parameter"} if allow_parameter else set())
    _check_keys(raw, keys, ctx)
    name = _name(_req(raw, "name", ctx), ctx)
    ctx = f"{ctx} {name}"
    value = _req(raw, "value", ctx)
    if not isinstance(value, str):
        value = _int(value, ctx)
    fmt = raw.get("format", "dec")
    if fmt not in ("dec", "hex"):
        raise SpecError(f"{ctx}: format must be 'dec' or 'hex', got {fmt!r}")
    return Constant(name, value, _text(_req(raw, "description", ctx), ctx), fmt,
                    bool(raw.get("parameter", False)))


def _parse_field(raw: dict[str, Any], reg_name: str, reg_access: str, width: int,
                 ctx: str, stem: str) -> Field:
    _check_keys(raw, {"name", "bits", "access", "reset", "description", "enum", "per_channel",
                      "c_name"}, ctx)
    name = _name(_req(raw, "name", ctx), ctx)
    ctx = f"{ctx}.{name}"
    hi, lo = _bits(_req(raw, "bits", ctx), width, ctx)
    access = _access(raw.get("access", reg_access), ctx)
    reset = _int(raw.get("reset", 0), f"{ctx} reset")
    if reset >> (hi - lo + 1):
        raise SpecError(f"{ctx}: reset {reset:#x} does not fit in {hi - lo + 1} bit(s)")
    if access == "W1S" and reset:
        raise SpecError(f"{ctx}: W1S fields read 0, reset must be 0")
    c_name = _name(raw.get("c_name", f"{stem}_{name}"), f"{ctx} c_name")
    return Field(name, lo, hi, access, reset, _text(_req(raw, "description", ctx), ctx), c_name,
                 raw.get("enum"), bool(raw.get("per_channel", False)))


def _parse_register(raw: dict[str, Any], width: int, ctx: str) -> Register:
    _check_keys(raw, {"name", "offset", "access", "reset", "description", "fields", "constant",
                      "same_layout_as", "c_name"}, ctx)
    name = _name(_req(raw, "name", ctx), ctx)
    ctx = f"{ctx} {name}"
    offset = _int(_req(raw, "offset", ctx), f"{ctx} offset")
    if offset % (width // 8):
        raise SpecError(f"{ctx}: offset {offset:#x} is not {width // 8}-byte aligned")
    access = _access(_req(raw, "access", ctx), ctx)
    reset = _int(_req(raw, "reset", ctx), f"{ctx} reset")
    if reset >> width:
        raise SpecError(f"{ctx}: reset {reset:#x} does not fit in {width} bits")
    if raw.get("constant") and access != "RO":
        raise SpecError(f"{ctx}: only RO registers can be constant")
    c_name = _name(raw.get("c_name", name), f"{ctx} c_name")
    fields = tuple(_parse_field(f, name, access, width, f"{ctx}", c_name)
                   for f in raw.get("fields") or ())
    if fields and raw.get("same_layout_as"):
        raise SpecError(f"{ctx}: give either fields or same_layout_as, not both")
    reg = Register(name, offset, access, reset, _text(_req(raw, "description", ctx), ctx), c_name,
                   fields, bool(raw.get("constant", False)), raw.get("same_layout_as"))
    _validate_fields(reg, ctx)
    return reg


def _validate_fields(reg: Register, ctx: str) -> None:
    seen: dict[str, Field] = {}
    used = 0
    for f in reg.fields:
        if f.name in seen:
            raise SpecError(f"{ctx}: duplicate field name {f.name}")
        if used & f.mask:
            other = next(o for o in seen.values() if o.mask & f.mask)
            raise SpecError(f"{ctx}: field {f.name}{f.bits_text} overlaps {other.name}{other.bits_text}")
        seen[f.name] = f
        used |= f.mask
        if reg.access != "RW" and f.access != reg.access:
            raise SpecError(f"{ctx}.{f.name}: access {f.access} differs from the {reg.access} "
                            "register (only RW registers may mix field access types)")
    if not reg.fields:
        return
    field_reset = sum(f.reset << f.lo for f in reg.fields)
    if field_reset != reg.reset:
        raise SpecError(f"{ctx}: register reset {reg.reset:#010x} disagrees with its field resets "
                        f"({field_reset:#010x})")


def _parse_enum(name: str, raw: dict[str, Any]) -> Enum:
    ctx = f"enum {name}"
    _check_keys(raw, {"c_prefix", "width", "values"}, ctx)
    width = _int(_req(raw, "width", ctx), f"{ctx} width")
    values: list[EnumValue] = []
    for v in _req(raw, "values", ctx):
        _check_keys(v, {"name", "value", "description"}, ctx)
        ev = EnumValue(_name(_req(v, "name", ctx), ctx), _int(_req(v, "value", ctx), ctx),
                       _text(_req(v, "description", ctx), ctx))
        if ev.value >> width:
            raise SpecError(f"{ctx}.{ev.name}: value {ev.value} does not fit in {width} bits")
        if any(o.name == ev.name for o in values):
            raise SpecError(f"{ctx}: duplicate name {ev.name}")
        if any(o.value == ev.value for o in values):
            raise SpecError(f"{ctx}: duplicate value {ev.value} ({ev.name})")
        values.append(ev)
    return Enum(name, _name(raw.get("c_prefix", name), ctx), width, tuple(values))


def _parse_descriptor(raw: dict[str, Any]) -> Descriptor:
    ctx = "descriptor"
    _check_keys(raw, {"size", "align", "fields"}, ctx)
    size = _int(_req(raw, "size", ctx), f"{ctx} size")
    fields: list[DescField] = []
    covered = 0
    for f in _req(raw, "fields", ctx):
        _check_keys(f, {"name", "offset", "size", "description", "bits"}, ctx)
        name = _name(_req(f, "name", ctx), ctx)
        fctx = f"{ctx}.{name}"
        off = _int(_req(f, "offset", fctx), f"{fctx} offset")
        fsize = _int(_req(f, "size", fctx), f"{fctx} size")
        if fsize not in (4, 8):
            raise SpecError(f"{fctx}: size must be 4 or 8 bytes, got {fsize}")
        if off % fsize:
            raise SpecError(f"{fctx}: offset {off:#x} is not naturally aligned for size {fsize}")
        if off + fsize > size:
            raise SpecError(f"{fctx}: bytes {off:#x}..{off + fsize - 1:#x} run past the "
                            f"{size}-byte descriptor")
        span = ((1 << fsize) - 1) << off
        if covered & span:
            raise SpecError(f"{fctx}: overlaps another descriptor field")
        covered |= span
        bits = tuple(_parse_field(b, name, "RW", fsize * 8, fctx, f"DESC_{name.upper()}")
                     for b in f.get("bits") or ())
        _validate_fields(Register(name, off, "RW", sum(b.reset << b.lo for b in bits), name,
                                  name, bits), fctx)
        fields.append(DescField(name, off, fsize, _text(_req(f, "description", fctx), fctx), bits))
    if len({f.name for f in fields}) != len(fields):
        raise SpecError(f"{ctx}: duplicate field names")
    return Descriptor(size, _int(_req(raw, "align", ctx), f"{ctx} align"), tuple(fields))


def _check_offsets(regs: tuple[Register, ...], limit: int, ctx: str, width_bytes: int) -> None:
    by_offset: dict[int, str] = {}
    for r in regs:
        if r.offset + width_bytes > limit:
            raise SpecError(f"{ctx} {r.name}: offset {r.offset:#x} is outside its {limit:#x}-byte space")
        if r.offset in by_offset:
            raise SpecError(f"{ctx} {r.name}: offset {r.offset:#x} overlaps {by_offset[r.offset]}")
        by_offset[r.offset] = r.name


def _check_cross(spec: Spec) -> None:
    """Block-wide consistency: names, layout references, enums, and CAPS vs constants."""
    names: dict[str, str] = {}
    for r in (*spec.registers, *spec.channels.registers):
        if r.name in names:
            raise SpecError(f"duplicate register name {r.name}")
        names[r.name] = r.name
    w = spec.block.reg_width // 8
    ch = spec.channels
    _check_offsets(spec.registers, spec.block.window_size, "register", w)
    _check_offsets(ch.registers, ch.stride, "channel register", w)
    ch_end = ch.base_of(ch.count)
    if ch_end > spec.block.window_size:
        raise SpecError(f"channels: {ch.count} x {ch.stride:#x} from {ch.base:#x} run past the window")
    for r in spec.registers:
        if ch.base <= r.offset < ch_end:
            raise SpecError(f"register {r.name}: offset {r.offset:#x} overlaps the channel block "
                            f"{ch.base:#x}..{ch_end - 1:#x}")
    for r in (*spec.registers, *ch.registers):
        if r.same_layout_as and r.same_layout_as not in names:
            raise SpecError(f"register {r.name}: same_layout_as {r.same_layout_as} does not exist")
        for f in r.fields:
            if f.enum is not None:
                if f.enum not in spec.enums:
                    raise SpecError(f"{r.name}.{f.name}: unknown enum {f.enum}")
                if spec.enums[f.enum].width > f.width:
                    raise SpecError(f"{r.name}.{f.name}: enum {f.enum} is wider than the field")
            if f.per_channel and f.width != ch.count:
                raise SpecError(f"{r.name}.{f.name}: per_channel field is {f.width} bits wide, "
                                f"expected one per channel ({ch.count})")
    names_c: dict[str, str] = {}
    for c in (*spec.constants, *spec.timing, *spec.platform_virt, *spec.platform_vector):
        if c.name in names_c:
            raise SpecError(f"duplicate constant name {c.name}")
        names_c[c.name] = c.name

    # The CAPS register advertises block constants; they must agree.
    expect = {
        "NUM_CH": spec.constant("NUM_CH"),
        "MAX_BURST": 1 << int(spec.constant("MAX_BURST_LOG2")),
        "ADDR_BITS": spec.constant("ADDR_BITS"),
        "BUS_BYTES": spec.constant("BUS_BYTES"),
    }
    caps = spec.global_register("CAPS")
    for fname, value in expect.items():
        if caps.field(fname).reset != value:
            raise SpecError(f"CAPS.{fname} reset {caps.field(fname).reset} disagrees with the "
                            f"block constants ({value})")
    pairs = [("NUM_CH", ch.count), ("DESC_SIZE", spec.descriptor.size),
             ("DESC_ALIGN", spec.descriptor.align), ("REG_SIZE", spec.block.window_size),
             ("VIRT_SIZE", spec.block.window_size)]
    for cname, value in pairs:
        if spec.constant(cname) != value:
            raise SpecError(f"constant {cname} = {spec.constant(cname)} disagrees with the "
                            f"structure ({value})")
    hi_bits = int(spec.constant("ADDR_BITS")) - spec.block.reg_width
    desc_hi = spec.channel_register("CH_DESC_HI")
    if desc_hi.field_mask != (1 << hi_bits) - 1:
        raise SpecError(f"CH_DESC_HI implements mask {desc_hi.field_mask:#x}, but ADDR_BITS "
                        f"needs {(1 << hi_bits) - 1:#x}")


def _resolve_layouts(regs: tuple[Register, ...]) -> tuple[Register, ...]:
    """Copy fields into registers declared with same_layout_as, using the register's access."""
    by_name = {r.name: r for r in regs}
    out: list[Register] = []
    for r in regs:
        if r.same_layout_as and r.same_layout_as in by_name:
            src = by_name[r.same_layout_as]
            fields = tuple(Field(f.name, f.lo, f.hi, r.access, f.reset, f.description, f.c_name,
                                 f.enum, f.per_channel) for f in src.fields)
            r = Register(r.name, r.offset, r.access, r.reset, r.description, r.c_name, fields,
                         r.constant, r.same_layout_as)
            _validate_fields(r, f"register {r.name}")
        out.append(r)
    return tuple(out)


def parse(raw: Any, source: Path = DEFAULT_SPEC) -> Spec:
    """Build a validated Spec from already-loaded YAML data."""
    if not isinstance(raw, dict):
        raise SpecError("top level must be a mapping")
    _check_keys(raw, {"schema", "block", "constants", "registers", "channels", "enums",
                      "descriptor", "timing", "platform"}, "top level")
    if raw.get("schema") != 1:
        raise SpecError(f"unsupported schema version {raw.get('schema')!r}, expected 1")
    b = _req(raw, "block", "top level")
    _check_keys(b, {"name", "title", "spec_version", "c_prefix", "reg_width", "window_size"}, "block")
    block = Block(_name(_req(b, "name", "block"), "block"), str(_req(b, "title", "block")),
                  str(_req(b, "spec_version", "block")), _name(_req(b, "c_prefix", "block"), "block"),
                  _int(_req(b, "reg_width", "block"), "block reg_width"),
                  _int(_req(b, "window_size", "block"), "block window_size"))
    if block.reg_width != 32:
        raise SpecError("block: only 32-bit registers are supported")
    width = block.reg_width

    regs = tuple(_parse_register(r, width, "register") for r in _req(raw, "registers", "top level"))
    c = _req(raw, "channels", "top level")
    _check_keys(c, {"name", "base", "stride", "count", "registers"}, "channels")
    ch_regs = tuple(_parse_register(r, width, "channel register")
                    for r in _req(c, "registers", "channels"))
    channels = Channels(_name(_req(c, "name", "channels"), "channels"),
                        _int(_req(c, "base", "channels"), "channels base"),
                        _int(_req(c, "stride", "channels"), "channels stride"),
                        _int(_req(c, "count", "channels"), "channels count"),
                        _resolve_layouts(ch_regs))
    plat = _req(raw, "platform", "top level")
    _check_keys(plat, {"virt", "vector"}, "platform")
    spec = Spec(
        block=block,
        constants=tuple(_parse_constant(x, "constant") for x in _req(raw, "constants", "top level")),
        registers=_resolve_layouts(regs),
        channels=channels,
        enums={n: _parse_enum(n, e) for n, e in (_req(raw, "enums", "top level") or {}).items()},
        descriptor=_parse_descriptor(_req(raw, "descriptor", "top level")),
        timing=tuple(_parse_constant(x, "timing", allow_parameter=True)
                     for x in _req(raw, "timing", "top level")),
        platform_virt=tuple(_parse_constant(x, "platform.virt") for x in _req(plat, "virt", "platform")),
        platform_vector=tuple(_parse_constant(x, "platform.vector")
                              for x in _req(plat, "vector", "platform")),
        source=source,
    )
    _check_cross(spec)
    return spec


def load(path: Path | str = DEFAULT_SPEC) -> Spec:
    """Load and validate a spec file."""
    path = Path(path)
    try:
        raw = yaml.safe_load(path.read_text())
    except yaml.YAMLError as e:
        raise SpecError(f"{path}: YAML syntax error: {e}") from e
    try:
        return parse(raw, path)
    except SpecError as e:
        raise SpecError(f"{path}: {e}") from None
