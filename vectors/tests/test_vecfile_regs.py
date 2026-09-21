"""The .vec format, the contract PRNG/hash, and the register table vs the generated header."""

from __future__ import annotations

import re

import pytest
import yaml

from vectors import regs
from vectors.vecfile import (ADV, END, MF, MR, MW, P, R, W, WAIT, VecError, fnv1a64,
                             format_ops, parse, xorshift_bytes)

from .conftest import REPO


def test_roundtrip_every_op_kind() -> None:
    ops = [P("lat_rd", 3), W(0x100, 0x403, "start"), R(0x104), MW(0x40000000, b"\x01\xab"),
           MF(0x40001000, 0x40, 7), MR(0x40001000, 0x40), ADV(120), WAIT(0x3, 5000), END()]
    text = format_ops(ops, "header line")
    assert "W 0x100 0x403" in text and "ADV 120" in text and "WAIT 0x3 5000" in text
    assert parse(text) == ops
    assert parse(text)[1].comment == "start"


@pytest.mark.parametrize("bad", [
    "W 0x100\nEND\n",            # arity
    "ADV 0x10\nEND\n",           # ns must be decimal
    "MW 0x40000000 ABCD\nEND\n",  # hexbytes must be lower-case
    "W 0x0 0x0\n",               # no END
    "W 0x0 0x0\nP lat_rd 2\nEND\n",  # P after another op
    "FOO 1\nEND\n",
])
def test_parse_rejects(bad: str) -> None:
    with pytest.raises(VecError):
        parse(bad)


def test_prng_and_hash_match_the_contract() -> None:
    # xorshift32 from seed 1: first state 0x00042021 -> byte 0x21
    assert xorshift_bytes(1, 1) == b"\x21"
    assert xorshift_bytes(0, 8) == xorshift_bytes(1, 8)  # seed 0 is replaced by 1
    assert xorshift_bytes(5, 4, skip=3) == xorshift_bytes(5, 7)[3:]
    assert fnv1a64(b"") == 0xCBF29CE484222325
    assert fnv1a64(b"a") == 0xAF63DC4C8601EC8C  # published FNV-1a 64 test vector


def test_register_table_matches_generated_c_header() -> None:
    header = (REPO / "include" / "chipsim_dma_regs.h").read_text()
    defines = dict(re.findall(r"#define (CSDMA_\w+)\s+(0x[0-9A-Fa-f]+|\d+)u?", header))
    for name in ("ID", "VERSION", "CAPS", "SOFT_RESET", "IRQ_STATUS", "IRQ_MASK",
                 "PERF_CYCLES_LO", "PERF_CYCLES_HI", "PERF_BYTES_LO", "PERF_BYTES_HI"):
        assert regs.offset(name) == int(defines[f"CSDMA_{name}"], 0), name
    for r in ("CH_CTRL", "CH_STATUS", "CH_DESC_LO", "CH_DESC_HI", "CH_CUR_DESC_LO",
              "CH_CUR_DESC_HI", "CH_BYTES_DONE", "CH_DESC_COUNT"):
        for ch in range(4):
            assert regs.offset(f"CH{ch}.{r}") == 0x100 + 0x40 * ch + int(defines[f"CSDMA_{r}"], 0)
    assert regs.lookup("ID").reset == int(defines["CSDMA_ID_VALUE"], 0)
    assert regs.lookup("CAPS").reset == int(defines["CSDMA_CAPS_VALUE"], 0)
    ctrl = regs.lookup("CH0.CH_CTRL")
    assert ctrl.field("BURST").mask == int(defines["CSDMA_CH_CTRL_BURST_MASK"], 0)
    assert regs.lookup("CH0.CH_STATUS").field("ERR_CODE").mask == \
        int(defines["CSDMA_CH_STATUS_ERR_MASK"], 0)


def test_register_table_matches_spec_yaml() -> None:
    try:
        spec = yaml.safe_load((REPO / "spec" / "chipsim_dma.yaml").read_text())
    except (OSError, yaml.YAMLError) as exc:
        pytest.skip(f"spec/chipsim_dma.yaml not loadable yet: {exc}")
    for r in spec["registers"]:
        mine = regs.lookup(r["name"])
        assert (mine.offset, mine.access, mine.reset) == (r["offset"], r["access"], r["reset"])
    ch = spec["channels"]
    for r in ch["registers"]:
        mine = regs.lookup(f"CH1.{r['name']}")
        assert mine.offset == ch["base"] + ch["stride"] + r["offset"]
        for f in r.get("fields", []):
            assert mine.field(f["name"])  # every field exists here too
    assert dict(regs.regmap().err_codes) == {
        v["name"]: v["value"] for v in spec["enums"]["ERR_CODE"]["values"]}


def test_fallback_table_equals_tools_regmap() -> None:
    generated = regs._from_tools_regmap()
    if generated is None:
        pytest.skip("tools.regmap not importable")
    assert regs._from_local_table() == generated
    assert regs.regmap() == generated


def test_decode_names_fields_and_enums() -> None:
    assert regs.decode(0x104, 0x504) == \
        "CH0.CH_STATUS=0x00000504 {BUSY=0, DONE=0, ERROR=1, ERR_CODE=ZERO_LEN}"
    assert "unlisted" in regs.decode(0x030, 0)
