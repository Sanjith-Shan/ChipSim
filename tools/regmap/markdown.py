"""Markdown register tables (gen-md) and the docs/REGISTERS.md consistency check (check-docs).

check-docs reads the tables of the hand-written spec and compares every machine-checkable fact
with the YAML: names, offsets, access, reset values, field bit ranges, field names, field access
and values written as `NAME` = N, and reserved ranges written as "bits [hi:lo]".
"""
from __future__ import annotations

import re
from dataclasses import dataclass

from .model import Field, Register, Spec


def _field_text(f: Field, show_access: bool, show_value: bool = False) -> str:
    name = f"`{f.name}[ch]`" if f.per_channel else f"`{f.name}`"
    text = f"{f.bits_text} {name}"
    if show_access:
        text += f" {f.access}"
    if show_value:
        text += f" = {f.reset}"
    return text


def _reg_desc(r: Register) -> str:
    if r.same_layout_as:
        return f"{r.description}. Same layout as `{r.same_layout_as}`"
    if not r.fields:
        return r.description
    parts = "; ".join(_field_text(f, r.mixed_access, r.constant) for f in r.fields)
    return f"{r.description}: {parts}"


def _reg_table(regs: tuple[Register, ...], width: int) -> list[str]:
    out = ["| Offset | Name | Access | Reset | Description |", "|---|---|---|---|---|"]
    for r in regs:
        reset = f"0x{r.reset:08X}" if r.reset else "0"
        out.append(f"| 0x{r.offset:0{width}X} | `{r.name}` | {r.access} | {reset} | {_reg_desc(r)} |")
    return out


def gen_md(spec: Spec) -> str:
    ch = spec.channels
    lines = ["<!-- GENERATED from spec/chipsim_dma.yaml by tools/regmap (gen-md). -->",
             f"# {spec.block.title} register map (spec {spec.block.spec_version})", "",
             "## Global registers", "", *_reg_table(spec.registers, 3), "",
             "## Channel registers", "",
             f"Channel `n` (0..{ch.count - 1}) lives at `0x{ch.base:X} + n * 0x{ch.stride:X}`. "
             "Offsets below are relative to that.", "", *_reg_table(ch.registers, 2), ""]
    for enum in spec.enums.values():
        lines += [f"## `{enum.name}` values", "", "| Code | Name | Raised when |", "|---|---|---|"]
        lines += [f"| {v.value} | `{v.name}` | {v.description} |" for v in enum.values]
        lines.append("")
    lines += ["## Descriptor format", "", "| Offset | Field | Size | Description |", "|---|---|---|---|"]
    for f in spec.descriptor.fields:
        desc = f.description
        if f.bits:
            desc += ". " + "; ".join(_field_text(b, False) for b in f.bits)
        lines.append(f"| 0x{f.offset:02X} | `{f.name}` | {f.size} | {desc} |")
    lines += ["", "## Timing", "", "| Parameter | Default | Meaning |", "|---|---|---|"]
    lines += [f"| `{t.name}` | {t.value} | {t.description} |" for t in spec.timing]
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------------- check-docs

_MENTION = re.compile(
    r"(?P<pre>bits\s+)?\[(?P<hi>\d+)(?::(?P<lo>\d+))?\]\s*"
    r"(?:`?(?P<name>[A-Za-z_]\w*)(?:\[ch\])?`?)?"
    r"(?:\s*=\s*(?P<val>\d+))?"
    r"(?:\s+(?P<acc>RO|RW|W1C|W1S)\b)?",
    re.IGNORECASE,
)
_LAYOUT = re.compile(r"Same layout as `(\w+)`")


@dataclass(frozen=True)
class Mention:
    hi: int
    lo: int
    name: str | None
    value: int | None
    access: str | None
    reserved: bool


def mentions(text: str) -> list[Mention]:
    """Bit-range mentions in a description cell."""
    out = []
    for m in _MENTION.finditer(text):
        hi = int(m["hi"])
        lo = int(m["lo"]) if m["lo"] is not None else hi
        reserved = m["pre"] is not None
        out.append(Mention(hi, lo, None if reserved else m["name"],
                           int(m["val"]) if m["val"] else None,
                           m["acc"].upper() if m["acc"] else None, reserved))
    return out


def _parse_int(text: str) -> int:
    return int(text.strip().strip("`"), 0)


def _tables(section: str) -> list[list[list[str]]]:
    """Every pipe table in a section, as rows of stripped cells (header and rule dropped)."""
    tables: list[list[list[str]]] = []
    current: list[list[str]] = []
    for line in section.splitlines() + [""]:
        if line.startswith("|"):
            current.append([c.strip() for c in line.strip().strip("|").split("|")])
        elif current:
            tables.append(current)
            current = []
    return [t for t in tables if len(t) >= 2]


def _section(doc: str, heading: str) -> str:
    """Text from a heading line starting with `heading` up to the next heading of that level."""
    level = heading.split(" ")[0]
    lines = doc.splitlines()
    for i, line in enumerate(lines):
        if line.startswith(heading):
            end = next((j for j in range(i + 1, len(lines))
                        if re.match(rf"^#{{1,{len(level)}}} ", lines[j])), len(lines))
            return "\n".join(lines[i + 1:end])
    raise LookupError(f"section '{heading}' not found")


def _names(cell: str) -> str:
    return cell.strip().strip("`")


def _check_fields(where: str, desc: str, fields: tuple[Field, ...], width: int,
                  errors: list[str], layout_of: str | None = None) -> None:
    layout = _LAYOUT.search(desc)
    if layout and layout.group(1) != layout_of:
        errors.append(f"{where}: doc says same layout as {layout.group(1)}, "
                      f"YAML says {layout_of or 'its own fields'}")
    seen: set[str] = set()
    used = 0
    for f in fields:
        used |= f.mask
    for m in mentions(desc):
        span = ((1 << (m.hi - m.lo + 1)) - 1) << m.lo
        if m.reserved:
            if m.hi >= width:
                errors.append(f"{where}: reserved bits [{m.hi}:{m.lo}] outside {width} bits")
            elif span & used:
                errors.append(f"{where}: doc says bits [{m.hi}:{m.lo}] are reserved, "
                              f"YAML has fields there")
            continue
        match = [f for f in fields if f.lo == m.lo and f.hi == m.hi]
        if not match:
            errors.append(f"{where}: doc mentions bits [{m.hi}:{m.lo}]"
                          f"{' ' + m.name if m.name else ''}, no YAML field has that range")
            continue
        f = match[0]
        seen.add(f.name)
        if m.name and m.name.upper() != f.name.upper():
            errors.append(f"{where}: bits {f.bits_text} named {m.name} in doc, {f.name} in YAML")
        if m.value is not None and m.value != f.reset:
            errors.append(f"{where}.{f.name}: doc value {m.value}, YAML reset {f.reset}")
        if m.access and m.access != f.access:
            errors.append(f"{where}.{f.name}: doc access {m.access}, YAML access {f.access}")
    if seen and not layout_of:
        for f in fields:
            if f.name not in seen:
                errors.append(f"{where}.{f.name}: YAML field {f.bits_text} not mentioned in doc")


def _check_reg_table(where: str, rows: list[list[str]], regs: tuple[Register, ...],
                     errors: list[str]) -> None:
    by_name = {r.name: r for r in regs}
    doc_names = []
    for row in rows[2:]:
        if len(row) < 5:
            errors.append(f"{where}: malformed row {row}")
            continue
        off, name, acc, reset, desc = row[:5]
        name = _names(name)
        doc_names.append(name)
        r = by_name.get(name)
        if r is None:
            errors.append(f"{where}: doc register {name} is not in the YAML")
            continue
        if _parse_int(off) != r.offset:
            errors.append(f"{where} {name}: doc offset {off}, YAML {r.offset:#05x}")
        if acc != r.access:
            errors.append(f"{where} {name}: doc access {acc}, YAML {r.access}")
        if _parse_int(reset) != r.reset:
            errors.append(f"{where} {name}: doc reset {reset}, YAML {r.reset:#010x}")
        _check_fields(f"{where} {name}", desc, r.fields, 32, errors, r.same_layout_as)
    for r in regs:
        if r.name not in doc_names:
            errors.append(f"{where}: YAML register {r.name} missing from the doc table")
    if doc_names != [r.name for r in regs if r.name in doc_names]:
        errors.append(f"{where}: register order differs between doc and YAML")


def check_docs(spec: Spec, doc: str) -> list[str]:
    """Return every disagreement between docs/REGISTERS.md text and the spec (empty = OK)."""
    errors: list[str] = []

    def table(heading: str, header_start: str) -> list[list[str]] | None:
        try:
            sec = _section(doc, heading)
        except LookupError as e:
            errors.append(str(e))
            return None
        for t in _tables(sec):
            if "|".join(t[0]).startswith(header_start):
                return t
        errors.append(f"section '{heading}': no table with header starting '{header_start}'")
        return None

    if (t := table("### 2.1", "Offset|Name|Access")) is not None:
        _check_reg_table("2.1", t, spec.registers, errors)
    if (t := table("### 2.2", "Offset|Name|Access")) is not None:
        _check_reg_table("2.2", t, spec.channels.registers, errors)
        ch = spec.channels
        m = re.search(r"Channel `n` \(0\.\.(\d+)\) lives at `0x([0-9A-Fa-f]+) \+ n \* 0x([0-9A-Fa-f]+)`",
                      _section(doc, "### 2.2"))
        if not m:
            errors.append("2.2: channel base/stride sentence not found")
        elif (int(m[1]) + 1, int(m[2], 16), int(m[3], 16)) != (ch.count, ch.base, ch.stride):
            errors.append(f"2.2: doc channels 0..{m[1]} at 0x{m[2]} + n * 0x{m[3]}, YAML "
                          f"0..{ch.count - 1} at {ch.base:#x} + n * {ch.stride:#x}")

    enum = spec.enums.get("ERR_CODE")
    if enum and (t := table("### 2.2", "Code|Name")) is not None:
        doc_vals = {_names(r[1]): _parse_int(r[0]) for r in t[2:]}
        yaml_vals = {v.name: v.value for v in enum.values}
        for name in sorted(set(doc_vals) | set(yaml_vals)):
            if doc_vals.get(name) != yaml_vals.get(name):
                errors.append(f"ERR_CODE {name}: doc {doc_vals.get(name)}, YAML {yaml_vals.get(name)}")

    if (t := table("## 3.", "Offset|Field|Size")) is not None:
        fields = {f.name: f for f in spec.descriptor.fields}
        doc_names = []
        for row in t[2:]:
            off, name, size, desc = row[:4]
            name = _names(name)
            doc_names.append(name)
            f = fields.get(name)
            if f is None:
                errors.append(f"3: doc descriptor field {name} is not in the YAML")
                continue
            if (_parse_int(off), int(size)) != (f.offset, f.size):
                errors.append(f"3 {name}: doc offset {off} size {size}, YAML {f.offset:#04x} "
                              f"size {f.size}")
            _check_fields(f"3 {name}", desc, f.bits, f.size * 8, errors)
        for name in fields:
            if name not in doc_names:
                errors.append(f"3: YAML descriptor field {name} missing from the doc")

    if (t := table("## 5.", "Parameter|Default")) is not None:
        doc_t = {_names(r[0]): _parse_int(r[1]) for r in t[2:]}
        yaml_t = {c.name: c.value for c in spec.timing}
        for name in sorted(set(doc_t) | set(yaml_t)):
            if doc_t.get(name) != yaml_t.get(name):
                errors.append(f"5 timing {name}: doc {doc_t.get(name)}, YAML {yaml_t.get(name)}")

    m = re.search(r"\*\*Spec version ([\d.]+)\.\*\*", doc)
    if not m or m.group(1) != spec.block.spec_version:
        errors.append(f"spec version: doc {m.group(1) if m else '?'}, YAML {spec.block.spec_version}")
    return errors
