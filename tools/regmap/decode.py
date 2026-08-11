"""Debug decoders: register values, descriptors, and annotated traces.

    decode_reg(spec, 0x144, 0x304)
    -> 'CH1.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 ERR_CODE=3 (DST_BUSERR)'
"""
from __future__ import annotations

import json
import re
from collections.abc import Iterable, Iterator
from pathlib import Path

from .model import Field, Register, Spec

DEFAULT_TRACE_PATTERN = r"(read|write).*?(0x[0-9a-fA-F]+).*?(0x[0-9a-fA-F]+)"
_VEC_W = re.compile(r"^\s*W\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)\s*(?:#.*)?$")


def window_offset(spec: Spec, addr: int) -> int | None:
    """Map a window offset or an absolute virt address to a window offset (None if outside)."""
    if addr < spec.block.window_size:
        return addr
    base = int(spec.constant("VIRT_BASE"))
    if base <= addr < base + spec.block.window_size:
        return addr - base
    return None


def locate(spec: Spec, offset: int) -> tuple[str, Register] | None:
    """(label, register) for a window offset, e.g. ('CH1.CH_STATUS', reg); None if unmapped."""
    for r in spec.registers:
        if r.offset == offset:
            return r.name, r
    ch = spec.channels
    if ch.base <= offset < ch.base_of(ch.count):
        n, rel = divmod(offset - ch.base, ch.stride)
        for r in ch.registers:
            if r.offset == rel:
                return f"{ch.name}{n}.{r.name}", r
    return None


def _field_value(spec: Spec, f: Field, value: int) -> str:
    v = f.extract(value)
    if f.enum:
        return f"{v} ({spec.enums[f.enum].name_of(v) or 'UNDEFINED'})"
    if f.per_channel:
        return f"0b{v:0{f.width}b}"
    if f.width <= 16:
        return str(v)
    return f"{v:#x}"


def decode_fields(spec: Spec, fields: tuple[Field, ...], value: int, width: int = 32) -> str:
    parts = [f"{f.name}={_field_value(spec, f, value)}" for f in fields]
    used = 0
    for f in fields:
        used |= f.mask
    reserved = value & ~used & ((1 << width) - 1)
    if fields and reserved:
        parts.append(f"RESERVED={reserved:#x}!")
    return " ".join(parts)


def decode_reg(spec: Spec, addr: int, value: int, write: bool = False) -> str:
    """One-line decode of a register access. write=True renders 'NAME <- value'."""
    op = "<-" if write else "="
    offset = window_offset(spec, addr)
    if offset is None:
        return f"{addr:#x} {op} {value:#010x}: outside the register window"
    if offset % 4:
        return f"{offset:#05x} {op} {value:#010x}: unaligned access (bus error)"
    hit = locate(spec, offset)
    if hit is None:
        return f"{offset:#05x} {op} {value:#010x}: unmapped (RAZ/WI)"
    label, reg = hit
    head = f"{label} {op} {value:#010x}"
    if not reg.fields:
        return f"{head} ({value})"
    return f"{head}: {decode_fields(spec, reg.fields, value)}"


def decode_desc(spec: Spec, hexstr: str) -> str:
    """Multi-line decode of a descriptor given as its bytes in memory order (hex)."""
    clean = re.sub(r"0x|[\s_:]", "", hexstr)
    d = spec.descriptor
    if len(clean) != 2 * d.size:
        raise ValueError(f"descriptor needs {2 * d.size} hex chars, got {len(clean)}")
    raw = bytes.fromhex(clean)
    addr_bits = int(spec.constant("ADDR_BITS"))
    align = int(spec.constant("ADDR_ALIGN"))
    lines: list[str] = []
    warnings: list[str] = []
    values: dict[str, int] = {}
    for f in d.fields:
        v = int.from_bytes(raw[f.offset:f.offset + f.size], "little")
        values[f.name] = v
        text = f"{f.name:<5} = 0x{v:0{2 * f.size}x}"
        if f.bits:
            text += f": {decode_fields(spec, f.bits, v, f.size * 8)}"
        elif f.size == 4:
            text += f" ({v})"
        lines.append(text)
    last = any(b.name == "LAST" and b.extract(values[f.name]) for f in d.fields for b in f.bits)
    if values.get("len") == 0:
        warnings.append("len is 0 (ZERO_LEN)")
    for name in ("src", "dst"):
        if values[name] % align:
            warnings.append(f"{name} not {align}-byte aligned (ADDR_ALIGN)")
    for name in ("src", "dst", "next"):
        if values[name] >> addr_bits and not (name == "next" and last):
            warnings.append(f"{name} has bits above ADDR_BITS ({addr_bits}): bus error")
    if last:
        lines[-1] += " (ignored: LAST)"
    elif values["next"] % d.align:
        warnings.append(f"next not {d.align}-byte aligned (DESC_ALIGN on fetch)")
    return "\n".join(lines + [f"warning: {w}" for w in warnings])


# ------------------------------------------------------------------------------------- traces

def read_vec_ops(path: Path) -> list[list[str]]:
    """Op lines of a compiled .vec file, comments and blanks removed, in index order."""
    ops = []
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            ops.append(line.split())
    return ops


def _fmt_record(rec: dict) -> str:
    rest = " ".join(f"{k}={v}" for k, v in rec.items() if k not in ("k", "t", "i"))
    prefix = f"t={rec['t']} " if "t" in rec else ""
    prefix += f"i={rec['i']} " if "i" in rec else ""
    return f"{prefix}{rec['k']} {rest}".rstrip()


def annotate_results(spec: Spec, lines: Iterable[str],
                     vec_ops: list[list[str]] | None = None) -> Iterator[str]:
    """Decode a JSON-lines result stream (CONTRACT.md). With vec_ops, W ops are interleaved."""
    next_op = 0

    def writes_before(limit: int) -> Iterator[str]:
        nonlocal next_op
        while vec_ops is not None and next_op < min(limit, len(vec_ops)):
            op = vec_ops[next_op]
            if op[0] == "W" and len(op) >= 3:
                yield f"i={next_op} W {decode_reg(spec, int(op[1], 16), int(op[2], 16), write=True)}"
            next_op += 1

    for line in lines:
        if not line.strip():
            continue
        try:
            rec = json.loads(line)
        except json.JSONDecodeError:
            yield line.rstrip("\n")
            continue
        if "i" in rec:
            yield from writes_before(int(rec["i"]))
        if rec.get("k") == "R":
            yield (f"t={rec.get('t')} i={rec.get('i')} R "
                   f"{decode_reg(spec, int(rec['off'], 16), int(rec['val'], 16))}")
        else:
            yield _fmt_record(rec)
    yield from writes_before(len(vec_ops) if vec_ops else 0)


def annotate_text(spec: Spec, lines: Iterable[str],
                  pattern: str = DEFAULT_TRACE_PATTERN) -> Iterator[str]:
    """Append a decode to every text line with an (op, offset, value) match; pass others through.

    The pattern uses named groups op/off/val, or positional groups (op, off, val) or (off, val).
    Compiled .vec 'W <off> <val>' lines are recognised too.
    """
    rx = re.compile(pattern)
    for line in lines:
        line = line.rstrip("\n")
        if m := _VEC_W.match(line):
            yield f"{line}  -> {decode_reg(spec, int(m[1], 16), int(m[2], 16), write=True)}"
            continue
        m = rx.search(line)
        if not m:
            yield line
            continue
        named = m.groupdict()
        if "off" in named and "val" in named:
            op, off, val = named.get("op") or "", named["off"], named["val"]
        elif rx.groups >= 3:
            op, off, val = m.group(1), m.group(2), m.group(3)
        else:
            op, off, val = "", m.group(1), m.group(2)
        try:
            decoded = decode_reg(spec, int(off, 0), int(val, 0),
                                 write=op.lower().startswith("w"))
        except ValueError:
            yield line
            continue
        yield f"{line}  -> {decoded}"


def annotate(spec: Spec, path: Path, vec: Path | None = None,
             pattern: str = DEFAULT_TRACE_PATTERN) -> Iterator[str]:
    """Pick JSON-lines or text mode from the first non-blank line of the file."""
    lines = path.read_text().splitlines()
    first = next((l for l in lines if l.strip()), "")
    if first.lstrip().startswith("{"):
        return annotate_results(spec, lines, read_vec_ops(vec) if vec else None)
    return annotate_text(spec, lines, pattern)
