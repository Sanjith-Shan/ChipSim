"""Schema validation: the real spec loads, and every class of mistake fails with a clear message."""
from __future__ import annotations

from collections.abc import Callable
from typing import Any

import pytest
import yaml

from tools.regmap.model import SpecError, load, parse
from tools.regmap.symbols import build


def _reg(raw: dict[str, Any], name: str) -> dict[str, Any]:
    for r in raw["registers"] + raw["channels"]["registers"]:
        if r["name"] == name:
            return r
    raise KeyError(name)


def test_real_spec_loads(spec):
    assert spec.block.spec_version == "1.0"
    assert len(spec.registers) == 10
    assert [r.name for r in spec.channels.registers][:2] == ["CH_CTRL", "CH_STATUS"]
    assert spec.global_register("IRQ_MASK").fields[0].access == "RW"  # same_layout_as resolved
    assert spec.enums["ERR_CODE"].name_of(3) == "DST_BUSERR"


Mutation = Callable[[dict[str, Any]], None]

CASES: list[tuple[str, Mutation, str]] = [
    ("overlapping fields",
     lambda r: _reg(r, "CH_STATUS")["fields"].append({"name": "X", "bits": "9:9", "description": "x"}),
     r"field X\[9\] overlaps ERR_CODE\[11:8\]"),
    ("field outside 32 bits",
     lambda r: _reg(r, "CH_CTRL")["fields"].append({"name": "X", "bits": "32:31", "description": "x"}),
     r"outside the 32-bit register"),
    ("unquoted hi:lo (YAML base 60)",
     lambda r: _reg(r, "CH_CTRL")["fields"].append({"name": "X", "bits": 31 * 60 + 16, "description": "x"}),
     r"base-60"),
    ("hi < lo",
     lambda r: _reg(r, "CH_CTRL")["fields"].append({"name": "X", "bits": "12:14", "description": "x"}),
     r"hi < lo"),
    ("register reset disagrees with field resets",
     lambda r: _reg(r, "CAPS").update(reset=0x08281005),
     r"CAPS: register reset 0x08281005 disagrees with its field resets \(0x08281004\)"),
    ("field reset too wide",
     lambda r: _reg(r, "CAPS")["fields"][0].update(reset=16),
     r"reset 0x10 does not fit in 4 bit"),
    ("duplicate register name",
     lambda r: r["registers"].append({"name": "CAPS", "offset": 0x30, "access": "RO", "reset": 0,
                                      "description": "dup"}),
     r"duplicate register name CAPS"),
    ("duplicate field name",
     lambda r: _reg(r, "CH_CTRL")["fields"].append({"name": "ENABLE", "bits": 20, "description": "x"}),
     r"duplicate field name ENABLE"),
    ("overlapping offsets",
     lambda r: r["registers"].append({"name": "NEW", "offset": 0x10, "access": "RO", "reset": 0,
                                      "description": "x"}),
     r"NEW: offset 0x10 overlaps IRQ_STATUS"),
    ("unaligned offset",
     lambda r: _reg(r, "PERF_BYTES_HI").update(offset=0x2E),
     r"not 4-byte aligned"),
    ("channel register outside stride",
     lambda r: _reg(r, "CH_DESC_COUNT").update(offset=0x40),
     r"CH_DESC_COUNT: offset 0x40 is outside its 0x40-byte space"),
    ("global register inside channel block",
     lambda r: r["registers"].append({"name": "NEW", "offset": 0x180, "access": "RO", "reset": 0,
                                      "description": "x"}),
     r"overlaps the channel block"),
    ("channels past the window",
     lambda r: r["channels"].update(count=64),
     r"run past the window"),
    ("bad access type",
     lambda r: _reg(r, "CH_CTRL").update(access="WO"),
     r"access 'WO' is not one of"),
    ("RO register with RW field",
     lambda r: _reg(r, "CH_STATUS")["fields"][0].update(access="RW"),
     r"only RW registers may mix"),
    ("W1S field with reset 1",
     lambda r: (_reg(r, "SOFT_RESET").update(reset=1), _reg(r, "SOFT_RESET")["fields"][0].update(reset=1)),
     r"W1S fields read 0"),
    ("constant on a writable register",
     lambda r: _reg(r, "IRQ_MASK").update(constant=True),
     r"only RO registers can be constant"),
    ("unknown enum",
     lambda r: _reg(r, "CH_STATUS")["fields"][3].update(enum="NOPE"),
     r"unknown enum NOPE"),
    ("enum value too wide",
     lambda r: r["enums"]["ERR_CODE"]["values"].append({"name": "BIG", "value": 16, "description": "x"}),
     r"value 16 does not fit in 4 bits"),
    ("duplicate enum value",
     lambda r: r["enums"]["ERR_CODE"]["values"].append({"name": "AGAIN", "value": 3, "description": "x"}),
     r"duplicate value 3"),
    ("per-channel field width != channel count",
     lambda r: _reg(r, "IRQ_STATUS")["fields"][0].update(bits="4:0"),
     r"per_channel field is 5 bits wide"),
    ("CAPS disagrees with constants",
     lambda r: next(c for c in r["constants"] if c["name"] == "ADDR_BITS").update(value=48),
     r"CAPS.ADDR_BITS reset 40 disagrees"),
    ("descriptor fields overlap",
     lambda r: r["descriptor"]["fields"][2].update(offset=0x0C),
     r"descriptor.len: overlaps"),
    ("descriptor field past the end",
     lambda r: r["descriptor"]["fields"][4].update(offset=0x20),
     r"run past the 32-byte descriptor"),
    ("unknown key (typo)",
     lambda r: _reg(r, "CH_CTRL").update(rest=0),
     r"unknown key\(s\) \['rest'\]"),
    ("missing description",
     lambda r: _reg(r, "ID").pop("description"),
     r"missing required key 'description'"),
    ("multi-line description",
     lambda r: _reg(r, "ID").update(description="one\ntwo"),
     r"must be one line"),
    ("same_layout_as unknown",
     lambda r: _reg(r, "IRQ_MASK").update(same_layout_as="NOPE"),
     r"same_layout_as NOPE does not exist"),
    ("C symbol collision",
     lambda r: _reg(r, "CH_STATUS")["fields"][3].update(c_name="CH_CTRL_BURST"),
     r"symbol name collision: CH_CTRL_BURST_SHIFT"),
]


@pytest.mark.parametrize("mutate,message", [c[1:] for c in CASES], ids=[c[0] for c in CASES])
def test_invalid_spec_rejected(raw, mutate: Mutation, message: str):
    mutate(raw)
    with pytest.raises(SpecError, match=message):
        build(parse(raw))  # symbol collisions surface when the symbol table is built


def test_load_reports_path_and_yaml_errors(tmp_path):
    bad = tmp_path / "bad.yaml"
    bad.write_text("schema: 1\nblock: {name: [\n")
    with pytest.raises(SpecError, match=r"bad.yaml: YAML syntax error"):
        load(bad)
    bad.write_text(yaml.safe_dump({"schema": 2}))
    with pytest.raises(SpecError, match=r"bad.yaml: unsupported schema version 2"):
        load(bad)
