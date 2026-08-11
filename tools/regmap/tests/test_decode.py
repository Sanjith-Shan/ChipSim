"""Decoder outputs: single registers, descriptors, JSON-lines results and text traces."""
from __future__ import annotations

import json
from pathlib import Path

import pytest

from tools.regmap.cli import main
from tools.regmap.decode import annotate, decode_desc, decode_reg


@pytest.mark.parametrize("off,val,write,expected", [
    (0x144, 0x304, False, "CH1.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 ERR_CODE=3 (DST_BUSERR)"),
    (0x008, 0x08281004, False, "CAPS = 0x08281004: NUM_CH=4 MAX_BURST=16 ADDR_BITS=40 BUS_BYTES=8"),
    (0x010, 0x00010203, False, "IRQ_STATUS = 0x00010203: DONE=0b0011 DESC=0b0010 ERR=0b0001"),
    (0x1C0, 0x313, True, "CH3.CH_CTRL <- 0x00000313: ENABLE=1 START=1 ABORT=0 DESC_IRQ_ALL=1 BURST=3"),
    (0x0B000104, 0x2, False, "CH0.CH_STATUS = 0x00000002: BUSY=0 DONE=1 ERROR=0 ERR_CODE=0 (NONE)"),
    (0x104, 0x900, False, "CH0.CH_STATUS = 0x00000900: BUSY=0 DONE=0 ERROR=0 ERR_CODE=9 (UNDEFINED)"),
    (0x100, 0x80000001, False, "CH0.CH_CTRL = 0x80000001: ENABLE=1 START=0 ABORT=0 DESC_IRQ_ALL=0 "
                               "BURST=0 RESERVED=0x80000000!"),
    (0x158, 0x40, False, "CH1.CH_BYTES_DONE = 0x00000040 (64)"),
    (0x030, 0x1, False, "0x030 = 0x00000001: unmapped (RAZ/WI)"),
    (0x106, 0x1, False, "0x106 = 0x00000001: unaligned access (bus error)"),
    (0x2000, 0x1, False, "0x2000 = 0x00000001: outside the register window"),
])
def test_decode_reg(spec, off, val, write, expected):
    assert decode_reg(spec, off, val, write) == expected


def test_decode_cli(capsys):
    assert main(["decode", "0x144", "0x304"]) == 0
    assert capsys.readouterr().out.strip() == (
        "CH1.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 ERR_CODE=3 (DST_BUSERR)")


def _desc_hex(src: int, dst: int, length: int, flags: int, nxt: int) -> str:
    raw = (src.to_bytes(8, "little") + dst.to_bytes(8, "little") + length.to_bytes(4, "little")
           + flags.to_bytes(4, "little") + nxt.to_bytes(8, "little"))
    return raw.hex()


def test_decode_desc_good(spec):
    out = decode_desc(spec, _desc_hex(0x40001000, 0x40002000, 256, 0x3, 0))
    assert out.splitlines() == [
        "src   = 0x0000000040001000",
        "dst   = 0x0000000040002000",
        "len   = 0x00000100 (256)",
        "flags = 0x00000003: LAST=1 IRQ=1",
        "next  = 0x0000000000000000 (ignored: LAST)",
    ]


def test_decode_desc_warnings(spec):
    out = decode_desc(spec, _desc_hex(0x40001001, 1 << 40, 0, 0x4, 0x40003010))
    assert "flags = 0x00000004: LAST=0 IRQ=0 RESERVED=0x4!" in out
    assert "warning: len is 0 (ZERO_LEN)" in out
    assert "warning: src not 8-byte aligned (ADDR_ALIGN)" in out
    assert "warning: dst has bits above ADDR_BITS (40): bus error" in out
    assert "warning: next not 32-byte aligned (DESC_ALIGN on fetch)" in out


def test_decode_desc_bad_length(spec):
    with pytest.raises(ValueError, match="64 hex chars"):
        decode_desc(spec, "00" * 31)


VEC = """\
# a tiny vector
P lat_rd 0x2
W 0x014 0x00000001
MW 0x40000000 000102
W 0x108 0x40001000
W 0x100 0x00000003
WAIT 0x1 100000
R 0x104
R 0x010
END
"""


def _results() -> str:
    recs = [
        {"k": "hdr", "model": "qemu", "spec": "1.0", "params": {"lat_rd": 2, "lat_wr": 2}},
        {"k": "irq", "ch": 0, "level": 1, "t": 230},
        {"k": "WAIT", "i": 5, "t": 230, "lines": "0x1", "timeout": False},
        {"k": "R", "i": 6, "off": "0x104", "val": "0x00000002", "t": 230},
        {"k": "R", "i": 7, "off": "0x010", "val": "0x00000001", "t": 230},
        {"k": "end", "t": 230, "wall_s": 0.01, "ops": 9},
    ]
    return "\n".join(json.dumps(r) for r in recs) + "\n"


def test_trace_results_only(spec, tmp_path: Path):
    res = tmp_path / "out.jsonl"
    res.write_text(_results())
    lines = list(annotate(spec, res))
    assert "t=230 i=6 R CH0.CH_STATUS = 0x00000002: BUSY=0 DONE=1 ERROR=0 ERR_CODE=0 (NONE)" in lines
    assert "t=230 i=7 R IRQ_STATUS = 0x00000001: DONE=0b0001 DESC=0b0000 ERR=0b0000" in lines
    assert not any(" W " in l for l in lines)
    assert lines[0].startswith("hdr model=qemu")


def test_trace_results_with_vec(spec, tmp_path: Path):
    res, vec = tmp_path / "out.jsonl", tmp_path / "t.vec"
    res.write_text(_results())
    vec.write_text(VEC)
    lines = list(annotate(spec, res, vec))
    writes = [l for l in lines if " W " in l]
    assert writes == [
        "i=1 W IRQ_MASK <- 0x00000001: DONE=0b0001 DESC=0b0000 ERR=0b0000",
        "i=3 W CH0.CH_DESC_LO <- 0x40001000 (1073745920)",
        "i=4 W CH0.CH_CTRL <- 0x00000003: ENABLE=1 START=1 ABORT=0 DESC_IRQ_ALL=0 BURST=0",
    ]
    # Writes appear before the WAIT (i=5) that follows them, reads after.
    assert lines.index(writes[-1]) < next(i for i, l in enumerate(lines) if "WAIT" in l)


def test_trace_text_default_pattern(spec, tmp_path: Path):
    trace = tmp_path / "qemu.log"
    trace.write_text("12@1.5:chipsim_dma_write offset 0x100 value 0x3 size 4\n"
                     "unrelated line\n"
                     "12@1.6:chipsim_dma_read offset 0x104 value 0x304\n"
                     "W 0x1c0 0x1\n")
    lines = list(annotate(spec, trace))
    assert lines[0].endswith("-> CH0.CH_CTRL <- 0x00000003: ENABLE=1 START=1 ABORT=0 "
                             "DESC_IRQ_ALL=0 BURST=0")
    assert lines[1] == "unrelated line"
    assert lines[2].endswith("-> CH0.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 "
                             "ERR_CODE=3 (DST_BUSERR)")
    assert lines[3].endswith("-> CH3.CH_CTRL <- 0x00000001: ENABLE=1 START=0 ABORT=0 "
                             "DESC_IRQ_ALL=0 BURST=0")


def test_trace_text_custom_named_pattern(spec, tmp_path: Path, capsys):
    trace = tmp_path / "custom.log"
    trace.write_text("[mmio] addr=0x0b000014 data=0x00000f0f dir=wr\n")
    pattern = r"addr=(?P<off>0x[0-9a-f]+) data=(?P<val>0x[0-9a-f]+) dir=(?P<op>\w+)"
    assert main(["decode", "--trace", str(trace), "--pattern", pattern]) == 0
    assert capsys.readouterr().out.strip().endswith(
        "-> IRQ_MASK <- 0x00000f0f: DONE=0b1111 DESC=0b1111 ERR=0b0000")
