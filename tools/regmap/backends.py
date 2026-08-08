"""Output back ends: C header, SystemVerilog package, Python module.

Each one formats the symbol table from symbols.build(); none of them decides a name or value.
"""
from __future__ import annotations

from .model import Register, Spec
from .symbols import Const, Func, Heading, build

GEN_NOTE = "GENERATED from spec/chipsim_dma.yaml by tools/regmap. Do not edit by hand."
REGEN = "Regenerate: python -m tools.regmap gen-all"


def _hex(v: int, style: str) -> str:
    digits = {"off2": 2, "off3": 3, "hex32": 8}.get(style, 4 if v <= 0xFFFF else 8)
    return f"0x{v:0{digits}X}"


# ------------------------------------------------------------------------------------------- C

def _c_value(c: Const) -> str:
    match c.style:
        case "str":
            return f'"{c.value}"'
        case "shift":
            return str(c.value)
        case "bit":
            return f"(1u << {c.value})"
        case "dec":
            return f"{c.value}u"
        case _:
            return f"{_hex(int(c.value), c.style)}u"


def _c_func(f: Func, p: str) -> tuple[str, str]:
    sig = f"{p}{f.name}({', '.join(f.params)})"
    match f.kind:
        case "ch_base":
            base, stride = f.args
            return sig, f"({_hex(int(base), 'off3')}u + (n) * {_hex(int(stride), 'off2')}u)"
        case "ch_reg":
            return sig, f"({p}{f.args[0]}(n) + (r))"
        case "ch_bit":
            lo = int(f.args[0])
            return sig, "(1u << (ch))" if lo == 0 else f"(1u << ({lo} + (ch)))"
        case "ch_all":
            return sig, "(" + " | ".join(f"{p}{s}(ch)" for s in f.args) + ")"
    raise ValueError(f"unknown function kind {f.kind}")


def gen_c(spec: Spec) -> str:
    p = spec.block.c_prefix + "_"
    guard = f"{spec.block.name.upper()}_REGS_H"
    lines = [
        "/* SPDX-License-Identifier: MIT */",
        "/*",
        f" * {spec.block.title} register definitions, spec version {spec.block.spec_version}.",
        " *",
        f" * {GEN_NOTE}",
        f" * {REGEN}",
        " * See docs/REGISTERS.md for the behaviour behind every field.",
        " */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
    ]
    for it in build(spec):
        if isinstance(it, Heading):
            lines += ["", f"/* {it.text} */"]
            continue
        if isinstance(it, Func):
            name, value = _c_func(it, p)
        else:
            name, value = p + it.name, _c_value(it)
        comment = f" /* {it.comment} */" if it.comment else ""
        lines.append(f"#define {name:<27} {value}{comment}".rstrip())
    lines += ["", f"#endif /* {guard} */", ""]
    return "\n".join(lines)


# ------------------------------------------------------------------------------------------ SV

def _sv_const(c: Const) -> str:
    match c.style:
        case "str":
            return f'localparam string {c.name} = "{c.value}";'
        case "shift" | "dec":
            return f"localparam int unsigned {c.name} = {c.value};"
        case "bit":
            return (f"localparam int unsigned {c.name}_BIT = {c.value};\n"
                    f"  localparam logic [31:0] {c.name} = 32'h{1 << int(c.value):08X};")
        case _:
            return f"localparam logic [31:0] {c.name} = 32'h{int(c.value):08X};"


def _sv_func(f: Func) -> list[str]:
    name = f.name.lower()
    match f.kind:
        case "ch_base":
            base, stride = f.args
            body = f"return 32'h{int(base):X} + n * 32'h{int(stride):X};"
            args = "input int unsigned n"
        case "ch_reg":
            body = f"return {str(f.args[0]).lower()}(n) + r;"
            args = "input int unsigned n, input logic [31:0] r"
        case "ch_bit":
            body = f"return 32'h1 << ({int(f.args[0])} + ch);"
            args = "input int unsigned ch"
        case "ch_all":
            body = "return " + " | ".join(f"{s.lower()}(ch)" for s in f.args) + ";"
            args = "input int unsigned ch"
        case _:
            raise ValueError(f"unknown function kind {f.kind}")
    return [f"function automatic logic [31:0] {name}({args});", f"  {body}", "endfunction"]


def gen_sv(spec: Spec) -> str:
    pkg = f"{spec.block.name}_pkg"
    lines = [
        "// SPDX-License-Identifier: MIT",
        f"// {spec.block.title} register definitions, spec version {spec.block.spec_version}.",
        f"// {GEN_NOTE}",
        f"// {REGEN}",
        "// Names match the C header without the CSDMA_ prefix; per-channel helpers are",
        "// lower-case functions. Single-bit fields also get a <NAME>_BIT index.",
        f"package {pkg};",
    ]
    for it in build(spec):
        if isinstance(it, Heading):
            lines += ["", f"  // {it.text}"]
        elif isinstance(it, Func):
            lines += [f"  {line}" for line in _sv_func(it)]
        else:
            comment = f"  // {it.comment}" if it.comment else ""
            lines.append(f"  {_sv_const(it)}{comment}")
    for enum in spec.enums.values():
        lines += ["", f"  typedef enum logic [{enum.width - 1}:0] {{"]
        lines += [f"    {enum.c_prefix}_{v.name}_E = {enum.width}'d{v.value}"
                  + ("," if i < len(enum.values) - 1 else "")
                  for i, v in enumerate(enum.values)]
        lines.append(f"  }} {enum.name.lower()}_e;")
    lines += ["", "  // Register reset values"]
    lines += [f"  localparam logic [31:0] {r.name}_RESET = 32'h{r.reset:08X};"
              for r in (*spec.registers, *spec.channels.registers)]
    lines += [f"endpackage : {pkg}", ""]
    return "\n".join(lines)


# -------------------------------------------------------------------------------------- Python

def _py_func(f: Func) -> list[str]:
    name = f.name.lower()
    match f.kind:
        case "ch_base":
            base, stride = f.args
            return [f"def {name}(n: int) -> int:", f"    return {_hex(int(base), 'off3')} + n * "
                    f"{_hex(int(stride), 'off2')}"]
        case "ch_reg":
            return [f"def {name}(n: int, r: int) -> int:",
                    f"    return {str(f.args[0]).lower()}(n) + r"]
        case "ch_bit":
            return [f"def {name}(ch: int) -> int:", f"    return 1 << ({int(f.args[0])} + ch)"]
        case "ch_all":
            return [f"def {name}(ch: int) -> int:",
                    "    return " + " | ".join(f"{s.lower()}(ch)" for s in f.args)]
    raise ValueError(f"unknown function kind {f.kind}")


def _py_const(c: Const) -> str:
    match c.style:
        case "str":
            return f'{c.name} = "{c.value}"'
        case "shift" | "dec":
            return f"{c.name} = {c.value}"
        case "bit":
            return f"{c.name} = 1 << {c.value}"
        case _:
            return f"{c.name} = {_hex(int(c.value), c.style)}"


def gen_py(spec: Spec) -> str:
    lines = [
        f'"""{spec.block.title} register definitions, spec version {spec.block.spec_version}.',
        "",
        f"{GEN_NOTE}",
        f"{REGEN}",
        "Names match the C header without the CSDMA_ prefix. Stdlib only.",
        '"""',
        "from __future__ import annotations",
        "",
        "from typing import NamedTuple",
        "",
        f'SPEC_VERSION = "{spec.block.spec_version}"',
        "",
    ]
    for it in build(spec):
        if isinstance(it, Heading):
            lines += ["", f"# {it.text}"]
        elif isinstance(it, Func):
            lines += ["", *_py_func(it), ""]
        else:
            comment = f"  # {it.comment}" if it.comment else ""
            lines.append(f"{_py_const(it)}{comment}")

    lines += [
        "",
        "",
        "class Field(NamedTuple):",
        "    name: str",
        "    lo: int",
        "    width: int",
        "    access: str",
        "    reset: int",
        "    enum: str | None = None",
        "",
        "    @property",
        "    def mask(self) -> int:",
        "        return ((1 << self.width) - 1) << self.lo",
        "",
        "",
        "class Reg(NamedTuple):",
        "    name: str",
        "    offset: int",
        "    access: str",
        "    reset: int",
        "    fields: tuple[Field, ...]",
        "",
        "",
    ]

    def reg_table(var: str, regs: tuple[Register, ...]) -> None:
        lines.append(f"{var}: tuple[Reg, ...] = (")
        for r in regs:
            head = f"    Reg({r.name!r}, {_hex(r.offset, 'off3')}, {r.access!r}, {_hex(r.reset, 'hex32')}"
            if not r.fields:
                lines.append(f"{head}, ()),")
                continue
            lines.append(f"{head}, (")
            lines.extend(f"        Field({f.name!r}, {f.lo}, {f.width}, {f.access!r}, {f.reset}"
                      + (f", {f.enum!r}" if f.enum else "") + ")," for f in r.fields)
            lines.append("    )),")
        lines.append(")")

    reg_table("GLOBAL_REGS", spec.registers)
    reg_table("CHANNEL_REGS", spec.channels.registers)
    lines.append("")
    for enum in spec.enums.values():
        lines.append(f"{enum.name}_NAMES: dict[int, str] = {{")
        lines += [f"    {v.value}: {v.name!r}," for v in enum.values]
        lines.append("}")
    lines += [
        "",
        "",
        "def reg_at(offset: int) -> tuple[int | None, Reg] | None:",
        '    """(channel or None, register) at a window offset, or None if unmapped."""',
        "    for r in GLOBAL_REGS:",
        "        if r.offset == offset:",
        "            return None, r",
        f"    if {spec.channels.base:#x} <= offset < ch_base(NUM_CH):",
        f"        n, rel = divmod(offset - {spec.channels.base:#x}, CH_STRIDE)",
        "        for r in CHANNEL_REGS:",
        "            if r.offset == rel:",
        "                return n, r",
        "    return None",
        "",
    ]
    return "\n".join(lines)
