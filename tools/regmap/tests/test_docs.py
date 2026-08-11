"""check-docs: passes on the real docs/REGISTERS.md and catches each kind of doctored edit."""
from __future__ import annotations

import pytest

from tools.regmap.cli import DEFAULT_DOC, main
from tools.regmap.markdown import check_docs, mentions

DOC = DEFAULT_DOC.read_text()


def test_real_doc_agrees(spec):
    assert check_docs(spec, DOC) == []


def test_cli_check_docs(capsys):
    assert main(["check-docs"]) == 0
    assert "agrees" in capsys.readouterr().out


def test_mentions_parser():
    m = mentions("[0] `ENABLE` RW; [1] `START` W1S; [10:8] `BURST` RW. Bits [31:2] are reserved")
    assert [(x.hi, x.lo, x.name, x.access, x.reserved) for x in m] == [
        (0, 0, "ENABLE", "RW", False), (1, 1, "START", "W1S", False),
        (10, 8, "BURST", "RW", False), (31, 2, None, None, True)]
    m = mentions("[15:8] `MAX_BURST` = 16 beats; [31:16] major = 1; [3:0] `DONE[ch]`")
    assert [(x.name, x.value) for x in m] == [("MAX_BURST", 16), ("major", 1), ("DONE", None)]


# (what is doctored, old text, new text, expected error substring)
DOCTORED = [
    ("offset", "| 0x014 | `IRQ_MASK` |", "| 0x018 | `IRQ_MASK` |", "IRQ_MASK: doc offset 0x018"),
    ("access", "| 0x04 | `CH_STATUS` | RO |", "| 0x04 | `CH_STATUS` | RW |",
     "CH_STATUS: doc access RW, YAML RO"),
    ("reset", "| 0x008 | `CAPS` | RO | 0x08281004 |", "| 0x008 | `CAPS` | RO | 0x08281005 |",
     "CAPS: doc reset 0x08281005"),
    ("name", "| 0x1C | `CH_DESC_COUNT` |", "| 0x1C | `CH_DESC_CNT` |",
     "doc register CH_DESC_CNT is not in the YAML"),
    ("field range", "[11:8] `ERR_CODE`", "[12:8] `ERR_CODE`", "doc mentions bits [12:8] ERR_CODE"),
    ("field name", "[4] `DESC_IRQ_ALL`", "[4] `DESC_IRQ_EACH`", "named DESC_IRQ_EACH in doc"),
    ("field access", "[2] `ABORT` W1S", "[2] `ABORT` RW", "ABORT: doc access RW, YAML access W1S"),
    ("field value", "[23:16] `ADDR_BITS` = 40", "[23:16] `ADDR_BITS` = 48",
     "ADDR_BITS: doc value 48, YAML reset 40"),
    ("field dropped", "; [4] `DESC_IRQ_ALL` RW", "", "DESC_IRQ_ALL: YAML field [4] not mentioned"),
    ("reserved range", "(bits [31:8] of this register)", "(bits [31:4] of this register)",
     "doc says bits [31:4] are reserved, YAML has fields there"),
    ("layout ref", "Same layout as `IRQ_STATUS`", "Same layout as `CH_CTRL`",
     "doc says same layout as CH_CTRL"),
    ("register removed", "| 0x02C | `PERF_BYTES_HI` | RO | 0 | High half |\n", "",
     "YAML register PERF_BYTES_HI missing from the doc table"),
    ("enum value", "| 7 | `ABORTED` |", "| 9 | `ABORTED` |", "ERR_CODE ABORTED: doc 9, YAML 7"),
    ("enum name", "| 5 | `ZERO_LEN` |", "| 5 | `LEN_ZERO` |", "ERR_CODE LEN_ZERO: doc 5, YAML None"),
    ("descriptor offset", "| 0x18 | `next` | 8 |", "| 0x1C | `next` | 8 |", "3 next: doc offset 0x1C"),
    ("descriptor size", "| 0x10 | `len` | 4 |", "| 0x10 | `len` | 8 |", "3 len: doc offset 0x10 size 8"),
    ("descriptor flag bit", "[1] `IRQ`: raise", "[2] `IRQ`: raise", "3 flags: doc mentions bits [2:2] IRQ"),
    ("channel stride", "`0x100 + n * 0x40`", "`0x100 + n * 0x80`", "2.2: doc channels 0..3 at 0x100 + n * 0x80"),
    ("timing default", "| `T_DEC` | 2 |", "| `T_DEC` | 3 |", "5 timing T_DEC: doc 3, YAML 2"),
    ("spec version", "**Spec version 1.0.**", "**Spec version 1.1.**", "spec version: doc 1.1"),
]


@pytest.mark.parametrize("old,new,expected", [d[1:] for d in DOCTORED], ids=[d[0] for d in DOCTORED])
def test_doctored_doc_fails(spec, old: str, new: str, expected: str):
    assert DOC.count(old) == 1, f"test fixture text not found once in REGISTERS.md: {old!r}"
    errors = check_docs(spec, DOC.replace(old, new))
    assert any(expected in e for e in errors), errors


def test_cli_check_docs_fails_on_doctored_copy(tmp_path, capsys):
    doc = tmp_path / "REGISTERS.md"
    doc.write_text(DOC.replace("| 0x014 | `IRQ_MASK` |", "| 0x018 | `IRQ_MASK` |"))
    assert main(["check-docs", "--doc", str(doc)]) == 1
    assert "MISMATCH" in capsys.readouterr().err
