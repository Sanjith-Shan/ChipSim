"""The flat `.vec` vector format (docs/CONTRACT.md "Compiled .vec file").

One operation per line, `#` starts a comment. Numbers are hex with a `0x` prefix, except `ns`
values (ADV ns, WAIT timeout), which are decimal. The op index `i` used in result files and
expectation sidecars counts op lines only, starting at 0, and includes `P` and `END` lines.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable

OP_KINDS = ("P", "W", "R", "MW", "MF", "MR", "ADV", "WAIT", "END")
PARAM_NAMES = ("lat_rd", "lat_wr")


class VecError(ValueError):
    """A malformed `.vec` file or op."""


@dataclass(frozen=True)
class Op:
    """One vector operation.

    `args` holds ints, except `P` (name: str, value: int) and `MW` (addr: int, data: bytes).
    `comment` is free text emitted on the line before the op; it never affects behaviour.
    """

    kind: str
    args: tuple = ()
    comment: str = field(default="", compare=False)

    def __post_init__(self) -> None:
        if self.kind not in OP_KINDS:
            raise VecError(f"unknown op kind {self.kind!r}")

    def format(self) -> str:
        k, a = self.kind, self.args
        if k == "P":
            return f"P {a[0]} {a[1]:#x}"
        if k == "W":
            return f"W {a[0]:#x} {a[1]:#x}"
        if k == "R":
            return f"R {a[0]:#x}"
        if k == "MW":
            return f"MW {a[0]:#x} {bytes(a[1]).hex()}"
        if k == "MF":
            return f"MF {a[0]:#x} {a[1]:#x} {a[2]:#x}"
        if k == "MR":
            return f"MR {a[0]:#x} {a[1]:#x}"
        if k == "ADV":
            return f"ADV {a[0]}"
        if k == "WAIT":
            return f"WAIT {a[0]:#x} {a[1]}"
        return "END"

    def with_args(self, *args: object) -> "Op":
        return Op(self.kind, tuple(args), self.comment)


# Convenience constructors, used by the compiler, generator and tests.
def P(name: str, value: int, comment: str = "") -> Op:
    return Op("P", (name, value), comment)


def W(off: int, val: int, comment: str = "") -> Op:
    return Op("W", (off, val & 0xFFFFFFFF), comment)


def R(off: int, comment: str = "") -> Op:
    return Op("R", (off,), comment)


def MW(addr: int, data: bytes, comment: str = "") -> Op:
    return Op("MW", (addr, bytes(data)), comment)


def MF(addr: int, length: int, seed: int, comment: str = "") -> Op:
    return Op("MF", (addr, length, seed & 0xFFFFFFFF), comment)


def MR(addr: int, length: int, comment: str = "") -> Op:
    return Op("MR", (addr, length), comment)


def ADV(ns: int, comment: str = "") -> Op:
    return Op("ADV", (ns,), comment)


def WAIT(mask: int, timeout_ns: int, comment: str = "") -> Op:
    return Op("WAIT", (mask, timeout_ns), comment)


def END(comment: str = "") -> Op:
    return Op("END", (), comment)


def _int(tok: str, what: str, line_no: int) -> int:
    try:
        return int(tok, 0)
    except ValueError as exc:
        raise VecError(f"line {line_no}: bad {what} {tok!r}") from exc


def _ns(tok: str, line_no: int) -> int:
    if not tok.isdigit():
        raise VecError(f"line {line_no}: ns value must be decimal, got {tok!r}")
    return int(tok)


def parse_line(text: str, line_no: int = 0) -> Op | None:
    """Parse one line; returns None for blank and comment-only lines."""
    body = text.split("#", 1)[0].strip()
    if not body:
        return None
    tok = body.split()
    kind, rest = tok[0], tok[1:]
    arity = {"P": 2, "W": 2, "R": 1, "MW": 2, "MF": 3, "MR": 2, "ADV": 1, "WAIT": 2, "END": 0}
    if kind not in arity:
        raise VecError(f"line {line_no}: unknown op {kind!r}")
    if len(rest) != arity[kind]:
        raise VecError(f"line {line_no}: {kind} takes {arity[kind]} operands, got {len(rest)}")
    if kind == "P":
        if rest[0] not in PARAM_NAMES:
            raise VecError(f"line {line_no}: unknown parameter {rest[0]!r}")
        return Op("P", (rest[0], _int(rest[1], "value", line_no)))
    if kind == "MW":
        hexbytes = rest[1]
        if len(hexbytes) % 2 or hexbytes != hexbytes.lower():
            raise VecError(f"line {line_no}: MW hexbytes must be lower-case, 2 chars per byte")
        return Op("MW", (_int(rest[0], "address", line_no), bytes.fromhex(hexbytes)))
    if kind == "ADV":
        return Op("ADV", (_ns(rest[0], line_no),))
    if kind == "WAIT":
        return Op("WAIT", (_int(rest[0], "mask", line_no), _ns(rest[1], line_no)))
    return Op(kind, tuple(_int(t, "operand", line_no) for t in rest))


def parse(text: str) -> list[Op]:
    """Parse `.vec` text into ops. Comments directly above an op are attached to it."""
    ops: list[Op] = []
    pending: list[str] = []
    seen_other = False
    for line_no, line in enumerate(text.splitlines(), start=1):
        stripped = line.strip()
        if stripped.startswith("#"):
            pending.append(stripped[1:].strip())
            continue
        op = parse_line(line, line_no)
        if op is None:
            continue
        if op.kind == "P" and seen_other:
            raise VecError(f"line {line_no}: P only allowed before the first other op")
        seen_other = seen_other or op.kind != "P"
        ops.append(Op(op.kind, op.args, "\n".join(pending)))
        pending = []
    if not ops or ops[-1].kind != "END":
        raise VecError("vector must end with END")
    if any(op.kind == "END" for op in ops[:-1]):
        raise VecError("END must be the last op")
    return ops


def format_ops(ops: Iterable[Op], header: str = "") -> str:
    lines = [f"# {h}" if h else "#" for h in header.splitlines()] if header else []
    for op in ops:
        if op.comment:
            lines.extend(f"# {c}" if c else "#" for c in op.comment.splitlines())
        lines.append(op.format())
    return "\n".join(lines) + "\n"


def load(path: str | Path) -> list[Op]:
    return parse(Path(path).read_text())


def save(path: str | Path, ops: Iterable[Op], header: str = "") -> None:
    Path(path).write_text(format_ops(ops, header))


def params_of(ops: Iterable[Op]) -> dict[str, int]:
    return {op.args[0]: op.args[1] for op in ops if op.kind == "P"}


# --- the PRNG and hash the contract fixes, shared by every Python participant -----------------

def xorshift_bytes(seed: int, length: int, skip: int = 0) -> bytes:
    """`MF` byte stream: xorshift32, one byte (state & 0xFF) per step; seed 0 becomes 1."""
    state = (seed & 0xFFFFFFFF) or 1
    out = bytearray(length)
    for i in range(skip + length):
        state ^= (state << 13) & 0xFFFFFFFF
        state ^= state >> 17
        state ^= (state << 5) & 0xFFFFFFFF
        if i >= skip:
            out[i - skip] = state & 0xFF
    return bytes(out)


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h
