"""The YAML vector compiler."""

from __future__ import annotations

import json
import struct

import pytest

from vectors.compile import CompileError, Compiler
from vectors.vecfile import fnv1a64, parse, xorshift_bytes


def build(ops: list, **top: object):
    return Compiler({"ops": ops, **top}, "t").compile()


def test_symbolic_registers_fields_and_expressions() -> None:
    c = build([{"write": {"CH1.CH_CTRL": {"ENABLE": 1, "START": 1, "BURST": 4},
                          "ch2.desc_lo": "BASE + 0x40"}}], let={"BASE": 0x40000000})
    assert [op.format() for op in c.ops] == ["W 0x140 0x403", "W 0x188 0x40000040", "END"]


def test_read_expectations_are_masked_per_field_and_keyed_by_op_index() -> None:
    c = build([{"advance": 10},
               {"read": "CH0.CH_STATUS", "expect": {"DONE": 1, "ERR_CODE": "NONE"}},
               {"check": {"IRQ_STATUS": {"DONE": [0, 2]}, "ID": 0x43534D44}}],
              params={"lat_rd": 3})
    side = c.sidecar()
    assert c.ops[0].format() == "P lat_rd 0x3"
    assert side["expect"]["2"] == {"k": "R", "reg": "CH0.CH_STATUS", "val": "0x00000002",
                                   "mask": "0x00000f02"}
    assert side["expect"]["3"]["val"] == "0x00000005" and side["expect"]["3"]["mask"] == "0x0000000f"
    assert side["expect"]["4"]["mask"] == "0xffffffff"


def test_descriptor_chain_layout_defaults() -> None:
    c = build([{"descriptors": {"base": 0x40000000, "chain": [
        {"src": 0x40010000, "dst": 0x40020000, "len": 64, "irq": 1},
        {"src": 0x40010040, "dst": 0x40020040, "len": 8},
        {"src": 0x40010080, "dst": 0x40020080, "len": 16, "at": 0x40000100}]}}])
    mws = [op for op in c.ops if op.kind == "MW"]
    assert [op.args[0] for op in mws] == [0x40000000, 0x40000100]  # first two merged
    d0, d1 = struct.unpack("<QQIIQ", mws[0].args[1][:32]), struct.unpack("<QQIIQ", mws[0].args[1][32:])
    d2 = struct.unpack("<QQIIQ", mws[1].args[1])
    assert d0 == (0x40010000, 0x40020000, 64, 0b10, 0x40000020)   # IRQ, next = following slot
    assert d1[3:] == (0, 0x40000100)                              # next follows `at:`
    assert d2[3:] == (0b01, 0)                                    # final one gets LAST


def test_repeat_expands_a_chain() -> None:
    c = build([{"descriptors": {"base": 0x40000000, "chain": [
        {"src": 0x40010000, "dst": 0x40020000, "len": 8, "repeat": 3, "src_step": 8, "dst_step": 16}]}}])
    raw = c.ops[0].args[1]
    descs = [struct.unpack("<QQIIQ", raw[i:i + 32]) for i in range(0, 96, 32)]
    assert [d[1] for d in descs] == [0x40020000, 0x40020010, 0x40020020]
    assert [d[3] for d in descs] == [0, 0, 1]


def test_memory_expectation_segments() -> None:
    c = build([{"read_mem": {"addr": 0x40000000, "len": 12, "expect_equal_to": [
        {"seed": 7, "skip": 2, "len": 4}, {"zero": 4}, {"byte": 0xAA, "len": 4}]}}])
    want = xorshift_bytes(7, 4, 2) + bytes(4) + b"\xaa" * 4
    assert c.sidecar()["expect"]["0"] == {"k": "MR", "hash": f"{fnv1a64(want):#018x}",
                                          "hex": want.hex()}


def test_wait_irq_and_irq_edge_expectations() -> None:
    c = build([{"wait_irq": {"channels": [0, 3], "timeout": 500, "expect_t": 100}}],
              expect_irq={0: [[100, 1]]})
    assert c.ops[0].format() == "WAIT 0x9 500"
    side = c.sidecar()
    assert side["expect"]["0"] == {"k": "WAIT", "t": 100, "timeout": False}
    assert side["irq"] == {"0": [[100, 1]]}


@pytest.mark.parametrize("op", [
    {"fill": {"addr": 0x80000000, "len": 8, "seed": 1}},        # outside RAM
    {"write": {"CH9.CH_CTRL": 1}},                               # unknown register
    {"write": {"CH0.CH_CTRL": {"BURST": 9}}},                    # field overflow
    {"read_mem": {"addr": 0x40000000, "len": 4, "expect_equal_to": {"zero": 3}}},
    {"advance": "UNDEFINED_SYMBOL"},
    {"advance": 1, "fill": {"addr": 0x40000000, "len": 1, "seed": 1}},  # two op kinds
])
def test_compile_errors(op: dict) -> None:
    with pytest.raises(CompileError):
        build([op])


def test_written_vec_parses_back(tmp_path) -> None:
    c = build([{"comment": "hello: world"}, {"write": {"IRQ_MASK": 0xF0F0F}}])
    vec, side = c.write(tmp_path)
    assert parse(vec.read_text()) == c.ops
    assert json.loads(side.read_text())["profile"] == "single"


def test_compiler_rejects_reading_undefined_bytes_and_zero_latency(tmp_path) -> None:
    from vectors.compile import main
    bad = tmp_path / "bad.yaml"
    bad.write_text("""
ops:
  - descriptors: {base: 0x40000000, chain: [{src: 0x40010000, dst: 0x40020000, len: 1024}]}
  - write: {CH0.CH_DESC_LO: 0x40000000, CH0.CH_CTRL: {ENABLE: 1, START: 1, BURST: 4}}
  - advance: 300
  - write: {CH0.CH_CTRL: {ENABLE: 1, ABORT: 1}}
  - read_mem: {addr: 0x40020000, len: 256}
""")
    assert main([str(bad), "--out", str(tmp_path / "o")]) == 1
    assert not (tmp_path / "o" / "bad.vec").exists()
    with pytest.raises(CompileError):
        build([], params={"lat_rd": 0})


def test_models_exclude_goes_to_the_sidecar() -> None:
    assert build([], models_exclude=["rtl"]).sidecar()["models_exclude"] == ["rtl"]
