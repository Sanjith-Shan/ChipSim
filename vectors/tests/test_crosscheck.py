"""The cross-check catches a planted divergence; the shrinker turns it into a tiny repro."""

from __future__ import annotations

import json
import shutil
import sys
from pathlib import Path

from harness.crosscheck.cli import main as crosscheck_main
from harness.crosscheck.cli import run_crosscheck
from harness.crosscheck.compare import compare
from harness.crosscheck.models import Tolerances, runner_command
from harness.crosscheck.run import collect_vectors
from harness.crosscheck.shrink import Oracle, shrink, valid
from vectors import gen
from vectors.execute import execute
from vectors.vecfile import load

from .conftest import PLANTED_BUG_RUNNER, REPO

SUBSET = ["s4_2_single_transfer", "s4_3_abort_phases", "s4_3_abort_boundary_and_idle",
          "s2_2_start_gating", "s4_5_two_channel_concurrent"]


def subset(directed_vecs: Path, tmp_path: Path) -> Path:
    d = tmp_path / "vecs"
    d.mkdir()
    for name in SUBSET:
        for suffix in (".vec", ".expect.json"):
            shutil.copy(directed_vecs / f"{name}{suffix}", d)
    return d


def test_same_model_twice_is_clean(directed_vecs: Path, tmp_path: Path) -> None:
    vecs = collect_vectors([subset(directed_vecs, tmp_path)], tmp_path / "c")
    s = run_crosscheck(["spec-py", "spec-copy"], vecs, tmp_path / "out", jobs=4,
                       runner_overrides={"spec-copy": " ".join(runner_command("spec-py"))},
                       quiet=True)
    assert s["divergences_total"] == 0 and s["vectors_clean"] == len(SUBSET)
    assert s["timing_single_channel"]["spec-py:spec-copy"]["max_abs_ns"] == 0
    assert json.loads((tmp_path / "out" / "summary.json").read_text())["vectors"] == len(SUBSET)


def test_planted_bug_is_caught_with_triage_bundles(directed_vecs: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    rc = crosscheck_main(["--models", "spec-py,spec-bug", "--runner", f"spec-bug={PLANTED_BUG_RUNNER}",
                          "--vectors", str(subset(directed_vecs, tmp_path)), "-j", "4",
                          "--out", str(out)])
    assert rc == 1
    s = json.loads((out / "summary.json").read_text())
    diverged = {d["vector"] for d in s["divergences"]}
    # s2_2_start_gating aborts too, but its ABORT+START restart zeroes BYTES_DONE at once,
    # so the bug is invisible there; the cross-check must not report it.
    assert diverged == {"s4_3_abort_phases", "s4_3_abort_boundary_and_idle"}
    assert s["divergences_by_class"] == {"reg_value": 2, "expect": 2}
    pair = next(d for d in s["divergences"] if d["models"] == ["spec-py", "spec-bug"])
    bundle = out / pair["bundle"]
    report = (bundle / "report.txt").read_text()
    assert "CH_BYTES_DONE" in report and "[reg_value]" in report and "> op" in report
    assert {p.name for p in bundle.iterdir()} >= {"spec-py.jsonl", "spec-bug.jsonl", "report.txt"}


def test_compare_classes_and_tolerances() -> None:
    _, ops, side = gen.generate_one(2, 0, "single", gen.Knobs())
    a = execute(ops)
    b = [dict(r) for r in a]
    for r in b:
        if r["k"] in ("WAIT", "irq", "R"):
            r["t"] += 30
    assert compare(ops, side, a, b, tol_ns=50, contended=False).diffs == []
    assert {d.cls for d in compare(ops, side, a, b, tol_ns=0, contended=False).diffs} == {"timing"}
    assert compare(ops, side, a, b, tol_ns=0, contended=True).diffs == []
    assert Tolerances().ns("sc-at", "rtl") == 10 and Tolerances().ns("qemu", "sc-lt") == 0
    assert Tolerances({"rtl": 20}).ns("rtl", "qemu") == 20


def test_shrinker_reduces_planted_divergence_to_a_few_ops(directed_vecs: Path, tmp_path: Path) -> None:
    ops = load(directed_vecs / "s4_3_abort_phases.vec")
    oracle = Oracle(("spec-py", "spec-bug"), tmp_path, {"spec-bug": PLANTED_BUG_RUNNER})
    small, classes = shrink(ops, oracle, log=lambda _: None)
    assert "reg_value" in classes
    assert valid(small)
    assert len(small) <= 7, [op.format() for op in small]
    kinds = [op.kind for op in small]
    assert kinds.count("R") == 1 and kinds[-1] == "END"
    assert len(small) < len(ops) // 4


def test_shrink_cli_writes_minimised_vector(directed_vecs: Path, tmp_path: Path) -> None:
    import subprocess
    import sys
    vec = directed_vecs / "s4_3_abort_boundary_and_idle.vec"
    out = tmp_path / "min.vec"
    subprocess.run([sys.executable, "-m", "harness.crosscheck.shrink", str(vec), "--models",
                    "spec-py,spec-bug", "--runner", f"spec-bug={PLANTED_BUG_RUNNER}",
                    "--out", str(out)], cwd=REPO, check=True, capture_output=True)
    ops = load(out)
    assert len(ops) <= 8 and "CH_BYTES_DONE" in out.read_text()


def test_models_exclude_skips_that_model(directed_vecs: Path, tmp_path: Path) -> None:
    d = tmp_path / "v"
    d.mkdir()
    for suffix in (".vec", ".expect.json"):
        shutil.copy(directed_vecs / f"s4_4_same_instant{suffix}", d)
    vecs = collect_vectors([d], tmp_path / "c")
    # a runner that would fail if it were ever started
    s = run_crosscheck(["spec-py", "rtl"], vecs, tmp_path / "out",
                       runner_overrides={"rtl": "/nonexistent/chipsim_rtl_vec"}, quiet=True)
    assert s["divergences_total"] == 0 and s["runs_excluded_by_vector"] == 1


def test_shrinker_validity_rejects_undefined_reads(directed_vecs: Path) -> None:
    from vectors.vecfile import MR
    ops = load(directed_vecs / "s4_3_abort_phases.vec")
    assert valid(ops)
    end = ops.pop()
    assert not valid(ops + [MR(0x40020080, 8), end])


DELAYED_RUNNER = f"{sys.executable} -m vectors.tests.delayed_start"


def test_leftover_restart_vector_is_exact_on_reference_models_only(directed_vecs: Path,
                                                                   tmp_path: Path) -> None:
    """s2_2_start_gating restarts inside a leftover-burst window (spec 5.2). A model that
    delays that START is right if it models contention (rtl, sc-at) and wrong otherwise."""
    d = tmp_path / "v"
    d.mkdir()
    for suffix in (".vec", ".expect.json"):
        shutil.copy(directed_vecs / f"s2_2_start_gating{suffix}", d)
    vecs = collect_vectors([d], tmp_path / "c")
    assert vecs[0].leftover
    ok = run_crosscheck(["spec-py", "rtl", "sc-at"], vecs, tmp_path / "ok",
                        runner_overrides={"rtl": DELAYED_RUNNER, "sc-at": DELAYED_RUNNER},
                        quiet=True)
    assert ok["divergences_total"] == 0
    assert ok["timing_leftover_report"]["rtl:sc-at"]["max_abs_ns"] == 0
    bad = run_crosscheck(["spec-py", "qemu"], vecs, tmp_path / "bad",
                         runner_overrides={"qemu": DELAYED_RUNNER}, quiet=True)
    assert {"timing", "reg_value", "expect"} <= set(bad["divergences_by_class"])
