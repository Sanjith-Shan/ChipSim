"""Triage bundles: everything needed to reproduce and understand one divergence."""

from __future__ import annotations

import json
import shutil
from pathlib import Path

from harness.crosscheck.compare import Diff, describe_op
from harness.crosscheck.run import RunResult, Vector


def _fmt(v: object) -> str:
    return json.dumps(v) if not isinstance(v, str) else v


def write_bundle(root: Path, seq: int, vec: Vector, ref: str, other: str, diffs: list[Diff],
                 runs: dict[str, RunResult], tol_ns: int) -> Path:
    """One directory per (vector, model pair): the vector, its sidecar, every model's output,
    and report.txt with the first differing record of each divergence class, decoded."""
    vs_expect = ref == other
    d = root / (f"{seq:04d}_{vec.name}__{ref}_vs_expectations" if vs_expect
                else f"{seq:04d}_{vec.name}__{ref}_vs_{other}")
    d.mkdir(parents=True, exist_ok=True)
    shutil.copy(vec.path, d / vec.path.name)
    if vec.sidecar is not None:
        (d / f"{vec.name}.expect.json").write_text(json.dumps(vec.sidecar, indent=1) + "\n")
    for model, run in runs.items():
        if run.out.exists():
            shutil.copy(run.out, d / f"{model}.jsonl")
    who = f"{ref} vs the expectation sidecar" if vs_expect else \
        f"{ref} (reference) vs {other}; time tolerance {tol_ns} ns"
    repro = f"python -m harness.crosscheck.shrink {d / vec.path.name} --models spec-py,{ref}" \
        if vs_expect else f"python -m harness.crosscheck.shrink {d / vec.path.name} --models {ref},{other}"
    lines = [f"vector     {vec.name}  ({vec.path})",
             f"profile    {(vec.sidecar or {}).get('profile', 'single')}",
             f"models     {who}",
             f"classes    {', '.join(sorted({x.cls for x in diffs}))}",
             f"repro      {repro}",
             ""]
    seen: set[str] = set()
    for diff in diffs:
        if diff.cls in seen:
            continue
        seen.add(diff.cls)
        count = sum(1 for x in diffs if x.cls == diff.cls)
        lines += [f"[{diff.cls}] first of {count}",
                  f"  at       {describe_op(vec.ops, diff.i)}",
                  f"  detail   {diff.detail}"]
        if diff.cls in ("protocol", "wait"):
            lines += [f"  {ref:<8} {_fmt(diff.a)}", f"  {other:<8} {_fmt(diff.b)}"]
        if diff.i is not None:
            lo = max(0, diff.i - 4)
            lines.append("  context:")
            lines += [f"    {'>' if j == diff.i else ' '} {describe_op(vec.ops, j)}"
                      for j in range(lo, min(len(vec.ops), diff.i + 2))]
        lines.append("")
    (d / "report.txt").write_text("\n".join(lines))
    return d
