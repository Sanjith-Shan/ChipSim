"""The constrained-random generator and coverage closure."""

from __future__ import annotations

import filecmp
from pathlib import Path

import pytest

from vectors import gen
from vectors.coverage import Coverage
from vectors.execute import Executor
from vectors.expectations import spec_check
from vectors.specmodel import SpecModel


def test_same_seed_same_files(tmp_path: Path) -> None:
    for d in ("a", "b"):
        assert gen.main(["--seed", "7", "--count", "12", "--out", str(tmp_path / d)]) == 0
    a, b = sorted((tmp_path / "a").iterdir()), sorted((tmp_path / "b").iterdir())
    assert [p.name for p in a] == [p.name for p in b] and len(a) == 24
    assert all(filecmp.cmp(x, y, shallow=False) for x, y in zip(a, b))


def test_vector_depends_only_on_seed_and_index() -> None:
    knobs = gen.Knobs()
    _, alone, _ = gen.generate_one(3, 5, "single", knobs)
    _, again, _ = gen.generate_one(3, 5, "single", knobs)
    _, other, _ = gen.generate_one(4, 5, "single", knobs)
    assert alone == again and alone != other


@pytest.mark.parametrize("profile", ["single", "contended"])
def test_generated_vectors_are_valid_and_self_consistent(profile: str) -> None:
    for i in range(30):
        _, ops, side = gen.generate_one(11, i, profile, gen.Knobs())
        assert spec_check(ops, side) == [], f"vector {i}"
        assert side["profile"] == profile


def test_single_profile_never_has_two_busy_channels() -> None:
    for i in range(30):
        _, ops, _ = gen.generate_one(5, i, "single", gen.Knobs())
        m = SpecModel()
        ex = Executor(m)
        for op in ops:
            ex.step(op)
            assert bin(m.busy_mask()).count("1") <= 1


def test_contended_profile_overlaps_channels_on_disjoint_memory() -> None:
    peak = 0
    for i in range(20):
        _, ops, side = gen.generate_one(9, i, "contended", gen.Knobs())
        m = SpecModel()
        ex = Executor(m)
        for op in ops:
            ex.step(op)
            peak = max(peak, bin(m.busy_mask()).count("1"))
        assert all("t" not in e for e in side["expect"].values() if e["k"] == "WAIT")
        assert side["timing_dependent"], "PERF_CYCLES reads must be flagged"
    assert peak >= 3


def test_knobs_steer_the_generator() -> None:
    knobs = gen.Knobs()
    knobs.error = {"zero_len": 1.0}
    knobs.abort_prob = knobs.soft_reset_prob = 0.0
    cov = Coverage()
    for i in range(10):
        cov.add_vector(gen.generate_one(1, i, "single", knobs)[1])
    hits = cov.hits["error_x_channel"]
    assert sum(hits.values()) > 0 and all(k.startswith("ZERO_LEN") for k in hits if hits[k])


def test_until_covered_closes(tmp_path: Path) -> None:
    assert gen.main(["--seed", "1", "--until-covered", "--max-count", "600",
                     "--out", str(tmp_path)]) == 0
