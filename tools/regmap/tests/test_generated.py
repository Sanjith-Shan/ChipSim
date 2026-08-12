"""Generated SV package and Python module: well-formed, current, and agreeing with the C header."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys

import pytest

from tools.regmap import backends, regs
from tools.regmap.cli import OUTPUTS, main
from tools.regmap.model import REPO_ROOT
from tools.regmap.symbols import build, const_values

_LOCALPARAM = re.compile(
    r"^  localparam (?:logic \[31:0\] (?P<n1>\w+) = 32'h(?P<hex>[0-9A-F]{8})"
    r"|int unsigned (?P<n2>\w+) = (?P<dec>\d+)"
    r'|string (?P<n3>\w+) = "(?P<str>[^"]*)");(?:  // .*)?$')


def test_check_passes_on_repo(capsys):
    assert main(["check"]) == 0
    assert "up to date" in capsys.readouterr().out


def test_check_fails_on_stale_file(monkeypatch, tmp_path, capsys):
    stale = tmp_path / "chipsim_dma_regs.h"
    stale.write_text("/* old */\n")
    monkeypatch.setitem(OUTPUTS, "gen-c", (stale, backends.gen_c))
    assert main(["check"]) == 1
    assert "STALE" in capsys.readouterr().err


def test_generation_independent_of_hash_seed():
    """Run the generator in fresh interpreters with different hash seeds; output must match."""
    outs = []
    for seed in ("1", "2"):
        env = {**os.environ, "PYTHONHASHSEED": seed}
        res = subprocess.run([sys.executable, "-c",
                              "from tools.regmap import backends, model;"
                              "s = model.load(); print(backends.gen_c(s) + backends.gen_sv(s))"],
                             cwd=REPO_ROOT, env=env, capture_output=True, text=True, check=True)
        outs.append(res.stdout)
    assert outs[0] == outs[1]


def test_python_module_matches_symbols(spec):
    values = const_values(build(spec))
    for name, value in values.items():
        assert getattr(regs, name) == value, name
    assert regs.ch_base(3) == 0x1C0
    assert regs.ch_reg(1, regs.CH_STATUS) == 0x144
    assert regs.irq_ch_all(1) == 0x00020202
    assert regs.ERR_CODE_NAMES[8] == "ADDR_ALIGN"
    ch, reg = regs.reg_at(0x104)
    assert (ch, reg.name, reg.fields[3].mask) == (0, "CH_STATUS", 0xF00)
    assert regs.reg_at(0x0F0) is None


def _sv_text(spec) -> str:
    return backends.gen_sv(spec)


def test_sv_package_structure(spec):
    lines = _sv_text(spec).splitlines()
    pkg = [l for l in lines if l.startswith("package ")]
    end = [l for l in lines if l.startswith("endpackage")]
    assert pkg == ["package chipsim_dma_pkg;"] and end == ["endpackage : chipsim_dma_pkg"]
    assert lines.index(pkg[0]) < lines.index(end[0])
    text = "\n".join(lines)
    assert text.count("function automatic") == text.count("endfunction")
    assert text.count("typedef enum") == 1 and re.search(r"\} err_code_e;", text)


def test_sv_localparams_well_formed_and_match_c(spec):
    values = const_values(build(spec))
    names: set[str] = set()
    for line in _sv_text(spec).splitlines():
        if "localparam" not in line:
            continue
        m = _LOCALPARAM.match(line)
        assert m, f"malformed localparam: {line!r}"
        name = m["n1"] or m["n2"] or m["n3"]
        assert name not in names, f"duplicate {name}"
        names.add(name)
        value = int(m["hex"], 16) if m["hex"] else int(m["dec"]) if m["dec"] else m["str"]
        if name.endswith("_BIT"):
            assert values[name[:-4]] == 1 << int(value)
        elif name.endswith("_RESET"):
            continue
        else:
            assert values[name] == value, name
    assert set(values) <= names


def test_sv_on_disk_is_current(spec):
    path, gen = OUTPUTS["gen-sv"]
    assert path.read_text() == gen(spec)


@pytest.mark.skipif(shutil.which("verilator") is None, reason="verilator not installed here")
def test_sv_verilator_lint():
    res = subprocess.run(["verilator", "--lint-only", "-Wall", "-Wno-UNUSEDPARAM",
                          str(OUTPUTS["gen-sv"][0])], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr


def test_gen_md_mentions_every_register(spec, capsys):
    assert main(["gen-md"]) == 0
    out = capsys.readouterr().out
    for r in (*spec.registers, *spec.channels.registers):
        assert f"`{r.name}`" in out
    assert "| 0x104 |" not in out and "| 0x04 | `CH_STATUS` | RO | 0 |" in out
