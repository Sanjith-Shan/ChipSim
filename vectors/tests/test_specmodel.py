"""The executable spec model: directed expectations, an independent timing formula, the runner."""

from __future__ import annotations

import json
import random
import subprocess
import sys
from pathlib import Path

import pytest

from vectors.compile import compile_file
from vectors.coverage import Coverage, vec_files
from vectors.execute import execute
from vectors.expectations import spec_check
from vectors.specmodel import Descriptor, F_LAST, SpecModel
from vectors.vecfile import load

from .conftest import DIRECTED, REPO


@pytest.mark.parametrize("path", DIRECTED, ids=lambda p: p.stem)
def test_spec_model_meets_every_directed_expectation(path: Path) -> None:
    """The directed expectations were derived by hand from REGISTERS.md; the model must agree."""
    comp = compile_file(path)
    assert comp.expect, "a directed vector without expectations checks nothing"
    assert spec_check(comp.ops, comp.sidecar()) == []


def test_directed_vectors_cover_the_directed_only_bins(directed_vecs: Path) -> None:
    cov = Coverage()
    for f in vec_files([directed_vecs]):
        cov.add_vector(load(f))
    assert ("abort_phase", "on_boundary") not in cov.missing(True)
    assert ("start_ignored", "abort_and_start") not in cov.missing(True)
    assert ("w1c", "set_wins") not in cov.missing(True)
    assert len(DIRECTED) >= 25


def closed_form_cycles(descs: list[tuple[int, int, int]], burst: int, lat_rd: int, lat_wr: int) -> int:
    """REGISTERS.md 5.1: T_desc = (LAT_RD + 4) + T_DEC + sum(LAT_RD + LAT_WR + 2 b_i)."""
    total = 0
    for s, d, n in descs:
        total += lat_rd + 4 + 2
        while n:
            c = min(8 << min(burst, 4), n, 4096 - s % 4096, 4096 - d % 4096)
            total += lat_rd + lat_wr + 2 * ((c + 7) // 8)
            s, d, n = s + c, d + c, n - c
    return total


@pytest.mark.parametrize("seed", range(25))
def test_event_model_matches_closed_form_timing(seed: int) -> None:
    rng = random.Random(seed)
    lat_rd, lat_wr, burst = rng.randint(1, 5), rng.randint(1, 5), rng.randrange(8)
    m = SpecModel(lat_rd=lat_rd, lat_wr=lat_wr)
    descs = []
    for i in range(rng.randint(1, 6)):
        s = 0x40100000 + i * 0x10000 + 8 * rng.randrange(512)
        d = 0x40800000 + i * 0x10000 + 8 * rng.randrange(512)
        descs.append((s, d, rng.randint(1, 9000)))
    for i, (s, d, n) in enumerate(descs):
        last = i == len(descs) - 1
        m.mem_write(0x40000000 + 32 * i, Descriptor(s, d, n, F_LAST if last else 0,
                                                    0x40000000 + 32 * (i + 1)).pack())
    m.write_reg(0x108, 0x40000000)
    m.write_reg(0x100, 1 | 2 | burst << 8)
    m.write_reg(0x014, 0x1)
    t, _, timed_out = m.wait(0x1, 10**9)
    assert not timed_out
    assert t == 10 * closed_form_cycles(descs, burst, lat_rd, lat_wr)
    assert m.read_reg(0x020) == t // 10  # PERF_CYCLES


def test_runner_cli_writes_contract_jsonl(directed_vecs: Path, tmp_path: Path) -> None:
    vec = directed_vecs / "s4_2_single_transfer.vec"
    out = tmp_path / "o.jsonl"
    subprocess.run([sys.executable, "-m", "vectors.specmodel_runner", "--vec", str(vec),
                    "--out", str(out), "--param", "lat_rd=3"], cwd=REPO, check=True)
    recs = [json.loads(line) for line in out.read_text().splitlines()]
    assert recs[0] == {"k": "hdr", "model": "spec-py", "spec": "1.0",
                       "params": {"lat_rd": 3, "lat_wr": 2}}
    assert recs[-1]["k"] == "end" and recs[-1]["ops"] == len(load(vec))
    wait = next(r for r in recs if r["k"] == "WAIT")
    assert wait["t"] == 830  # LAT_RD=3: (3+4) + 2 + 2 x (3+2+32) = 83 cycles
    kinds = [r["k"] for r in recs]
    assert kinds.index("irq") < kinds.index("WAIT")  # edges come before the record they caused


def test_runner_rejects_malformed_vector(tmp_path: Path) -> None:
    bad = tmp_path / "bad.vec"
    bad.write_text("W 0x100\n")
    proc = subprocess.run([sys.executable, "-m", "vectors.specmodel_runner", "--vec", str(bad),
                           "--out", str(tmp_path / "o.jsonl")], cwd=REPO, capture_output=True)
    assert proc.returncode != 0


def test_records_are_deterministic(directed_vecs: Path) -> None:
    ops = load(directed_vecs / "s4_3_abort_phases.vec")
    a, b = execute(ops), execute(ops)
    assert a[:-1] == b[:-1]  # all but the wall-clock `end` record


def _one_desc_model(length: int = 64) -> SpecModel:
    m = SpecModel()
    m.mem_write(0x40000000, Descriptor(0x40010000, 0x40020000, length, F_LAST, 0).pack())
    m.write_reg(0x108, 0x40000000)
    m.write_reg(0x014, 0x000F0F0F)
    m.write_reg(0x100, 0x403)
    return m


def test_set_wins_over_same_instant_w1c() -> None:
    m = _one_desc_model()
    t, lines, _ = m.wait(0x1, 10_000)
    assert t == 280 and lines == 0x1
    m.write_reg(0x010, 0x1)          # same instant as the DONE set: ignored (spec 4.4)
    assert m.read_reg(0x010) == 0x1
    m.advance(10)
    m.write_reg(0x010, 0x1)
    assert m.read_reg(0x010) == 0


def test_abort_in_write_burst_marks_destination_undefined() -> None:
    m = _one_desc_model(1024)
    m.advance(300)                   # chunk 1: read 80..260, write 260..440
    m.write_reg(0x100, 0x405)
    assert m.read_reg(0x118) == 0
    assert m.undefined == [(0x40020000, 0x40020080)]
    m.mem_fill(0x40020000, 0x40, 1)  # software rewrites part of it: that part is defined again
    assert m.undefined == [(0x40020040, 0x40020080)]


def test_abort_in_read_burst_leaves_nothing_undefined() -> None:
    m = _one_desc_model(1024)
    m.advance(200)
    m.write_reg(0x100, 0x405)
    assert m.undefined == []


def test_latencies_must_be_at_least_one() -> None:
    with pytest.raises(ValueError):
        SpecModel(lat_rd=0)


def test_wait_lines_are_masked() -> None:
    from vectors.vecfile import END, MW, W, WAIT
    ops = [MW(0x40000000, Descriptor(0x40010000, 0x40020000, 8, F_LAST, 0).pack()),
           W(0x014, 0x20001), W(0x108, 0x40000000), W(0x148, 0x80000000), W(0x100, 0x403),
           W(0x140, 0x403), WAIT(0x3, 1000), WAIT(0x2, 1000), WAIT(0x1, 1000), END()]
    waits = [r for r in execute(ops) if r["k"] == "WAIT"]
    assert [w["lines"] for w in waits] == ["0x2", "0x2", "0x1"]


def test_leftover_window_after_abort_in_a_burst_only() -> None:
    m = _one_desc_model(1024)
    m.advance(300)                  # chunk 1 write burst 260..440
    m.write_reg(0x100, 0x405)
    assert m.leftover_window_open() and m.leftover_until == 440
    m.advance(140)
    assert not m.leftover_window_open()
    m2 = _one_desc_model(1024)
    m2.advance(70)                  # decode: no burst on the bus
    m2.write_reg(0x100, 0x405)
    assert not m2.leftover_window_open()


def test_start_gating_is_the_only_directed_leftover_vector(directed_vecs: Path) -> None:
    from vectors.timing_class import classify
    found = {}
    for f in sorted(directed_vecs.glob("*.vec")):
        tc = classify(load(f))
        if tc.leftover_restarts:
            found[f.stem] = tc
    assert list(found) == ["s2_2_start_gating"]
    ops = load(directed_vecs / "s2_2_start_gating.vec")
    assert [ops[i].args[0] for i in found["s2_2_start_gating"].timing_dependent] == [0x020]


def test_copying_undefined_bytes_yields_undefined_bytes() -> None:
    """Random cross-check, seed 7: an ABORT+START restart re-ran an overlapping descriptor
    whose source held the aborted chunk's undefined bytes; its output is undefined too."""
    m = SpecModel()
    src = 0x40010000
    m.mem_write(0x40000000, Descriptor(src, src + 8, 1024, F_LAST, 0).pack())
    m.write_reg(0x108, 0x40000000)
    m.write_reg(0x100, 0x403)
    m.advance(300)                       # chunk 1 (src..+128 -> src+8..+136) in its write burst
    m.write_reg(0x100, 0x407)            # ABORT+START: restart the same chain
    assert m.undefined == [(src + 8, src + 136)]
    m.advance(10_000)
    assert m.read_reg(0x104) == 0x2
    assert m.undefined_overlap(src + 8, 1024)  # the restart copied undefined bytes forward
