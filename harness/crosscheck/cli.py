"""Cross-check: run every vector on every model and compare.

    python -m harness.crosscheck --models spec-py,qemu,sc-lt,sc-at,rtl \\
        --vectors vectors/directed --vectors build/vectors/random [-j 8] \\
        [--out results/crosscheck/<timestamp>] [--runner name='cmd'] [--tol rtl=50]

Each model is compared against the first one listed (the reference). Every model's output is
also checked against the vectors' expectation sidecars. Writes summary.json and one triage
bundle per diverging (vector, model pair) under the output directory. Exit 1 on any
divergence, runner failure or unmet expectation.
"""

from __future__ import annotations

import argparse
import datetime as dt
import itertools
import json
import statistics
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any, Sequence

from harness.crosscheck.compare import CLASSES, Diff, PairResult, compare
from harness.crosscheck.models import CONTENTION_AWARE, Tolerances
from harness.crosscheck.run import RunResult, Vector, collect_vectors, run_model
from harness.crosscheck.triage import write_bundle
from vectors.expectations import check_records_at


def _stats(deltas: list[int], tol: int) -> dict[str, Any]:
    if not deltas:
        return {"n": 0, "tolerance_ns": tol}
    absd = sorted(abs(d) for d in deltas)
    return {"n": len(absd), "tolerance_ns": tol, "max_abs_ns": absd[-1],
            "mean_abs_ns": round(statistics.fmean(absd), 2),
            "p95_abs_ns": absd[min(len(absd) - 1, int(0.95 * len(absd)))],
            "mean_signed_ns": round(statistics.fmean(deltas), 2),
            "within_tolerance": sum(1 for d in absd if d <= tol)}


def run_crosscheck(models: list[str], vectors: list[Vector], out: Path, jobs: int = 4,
                   runner_overrides: dict[str, str] | None = None,
                   tolerances: Tolerances | None = None, params: list[str] | None = None,
                   max_bundles: int = 200, quiet: bool = False) -> dict[str, Any]:
    tol = tolerances or Tolerances()
    ref = models[0]
    runs: dict[tuple[str, str], RunResult] = {}

    def job(mv: tuple[str, Vector]) -> RunResult:
        m, v = mv
        return run_model(m, v.path, out / "runs" / m / f"{v.name}.jsonl", runner_overrides, params)

    def selected(v: Vector) -> list[str]:
        """Models this vector applies to: a sidecar may exclude models that cannot hit its
        exact instants (e.g. `models_exclude: [rtl]` on same-instant race vectors)."""
        excluded = set((v.sidecar or {}).get("models_exclude", []))
        return [m for m in models if m not in excluded]

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        for r in pool.map(job, [(m, v) for v in vectors for m in selected(v)]):
            runs[(r.model, r.vector)] = r
    excluded_runs = len(vectors) * len(models) - len(runs)

    counts = {c: 0 for c in CLASSES}
    divergences: list[dict[str, Any]] = []
    pair_deltas: dict[str, list[int]] = {f"{a}:{b}": [] for a, b in itertools.combinations(models, 2)}
    contended_deltas: dict[str, list[int]] = {}
    leftover_deltas: dict[str, list[int]] = {}
    bundles = 0
    clean_vectors = 0
    for v in vectors:
        vmodels = selected(v)
        vruns = {m: runs[(m, v.name)] for m in vmodels}
        vec_diffs: list[tuple[str, str, list[Diff]]] = []
        for m, r in vruns.items():
            if not r.ok:
                vec_diffs.append((m, m, [Diff("runner_error", None, r.error)]))
            elif v.sidecar is not None:
                free = v.timing_free(m, CONTENTION_AWARE)
                t = None if free else tol.ns(m, "spec-py")
                problems = check_records_at(v.ops, v.sidecar, r.records, t,
                                            skip_timing_dependent=free)
                if problems:
                    vec_diffs.append((m, m, [Diff("expect", i, p) for i, p in problems]))
        for a, b in itertools.combinations(vmodels, 2):
            ra, rb = vruns[a], vruns[b]
            if not (ra.ok and rb.ok):
                continue
            # Leftover-burst vectors: exact within the reference-timing group, compared like
            # contended vectors as soon as a contention-modelling model is involved (spec 5.2).
            free = v.timing_free(a, CONTENTION_AWARE) or v.timing_free(b, CONTENTION_AWARE)
            pr: PairResult = compare(v.ops, v.sidecar, ra.records, rb.records, tol.ns(a, b), free)
            if v.contended:
                if {a, b} <= CONTENTION_AWARE:
                    contended_deltas.setdefault(f"{a}:{b}", []).extend(pr.time_deltas)
            elif free:
                if {a, b} <= CONTENTION_AWARE:
                    leftover_deltas.setdefault(f"{a}:{b}", []).extend(pr.time_deltas)
            else:
                pair_deltas[f"{a}:{b}"].extend(pr.time_deltas)
            if a == ref and pr.diffs:
                vec_diffs.append((a, b, pr.diffs))
        if not vec_diffs:
            clean_vectors += 1
        for a, b, diffs in vec_diffs:
            classes = sorted({d.cls for d in diffs})
            for c in classes:
                counts[c] += 1
            entry: dict[str, Any] = {"vector": v.name, "models": [a, b] if a != b else [a],
                                     "classes": classes, "first": diffs[0].detail}
            if bundles < max_bundles:
                entry["bundle"] = str(write_bundle(out / "divergences", bundles, v, a, b, diffs,
                                                   vruns, tol.ns(a, b)).relative_to(out))
                bundles += 1
            divergences.append(entry)
            if not quiet:
                print(f"DIVERGE {v.name} [{' vs '.join(entry['models'])}] {','.join(classes)}: "
                      f"{diffs[0].detail}", file=sys.stderr)

    wall = {m: {"runner_wall_s": round(sum(r.records[-1].get("wall_s", 0) for r in runs.values()
                                           if r.model == m and r.ok), 3),
                "host_s": round(sum(r.host_s for r in runs.values() if r.model == m), 3),
                "failed_runs": sum(1 for r in runs.values() if r.model == m and not r.ok)}
            for m in models}
    summary: dict[str, Any] = {
        "generated": dt.datetime.now().isoformat(timespec="seconds"),
        "command": " ".join(sys.argv),
        "reference_model": ref,
        "models": models,
        "vectors": len(vectors),
        "vectors_contended": sum(1 for v in vectors if v.contended),
        "vectors_leftover_restart": sum(1 for v in vectors if v.leftover),
        "vectors_clean": clean_vectors,
        "runs": len(runs),
        "runs_excluded_by_vector": excluded_runs,
        "divergences_total": len(divergences),
        "divergences_by_class": {c: n for c, n in counts.items() if n},
        "wall_time": wall,
        "timing_single_channel": {k: _stats(d, tol.ns(*k.split(":")))
                                  for k, d in pair_deltas.items()},
        "timing_contended_report": {k: _stats(d, tol.ns(*k.split(":")))
                                    for k, d in contended_deltas.items()},
        "timing_leftover_report": {k: _stats(d, tol.ns(*k.split(":")))
                                   for k, d in leftover_deltas.items()},
        "divergences": divergences,
    }
    out.mkdir(parents=True, exist_ok=True)
    (out / "summary.json").write_text(json.dumps(summary, indent=1) + "\n")
    return summary


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--models", required=True, help="comma-separated; the first is the reference")
    ap.add_argument("--vectors", action="append", required=True, type=Path,
                    help=".vec/.yaml files or directories (repeatable)")
    ap.add_argument("--out", type=Path, help="default results/crosscheck/<timestamp>")
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("--runner", action="append", default=[], help="name='command line'")
    ap.add_argument("--tol", action="append", default=[],
                    help="a:b=ns for a pair, or a=ns for a model against all others")
    ap.add_argument("--param", action="append", default=[], help="passed to every runner")
    args = ap.parse_args(argv)
    models = [m.strip() for m in args.models.split(",") if m.strip()]
    overrides = dict(r.split("=", 1) for r in args.runner)
    tol = Tolerances({k: int(v) for k, v in (t.split("=", 1) for t in args.tol)})
    out = args.out or Path("results/crosscheck") / dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    vectors = collect_vectors(args.vectors, out / "vectors")
    s = run_crosscheck(models, vectors, out, args.jobs, overrides, tol, args.param)
    print(f"{s['vectors']} vectors x {len(models)} models: {s['vectors_clean']} clean, "
          f"{s['divergences_total']} divergences {s['divergences_by_class']}")
    for pair, st in s["timing_single_channel"].items():
        if st["n"]:
            print(f"  timing {pair:<16} n={st['n']:<6} max|dt|={st['max_abs_ns']} ns "
                  f"(tolerance {st['tolerance_ns']} ns)")
    for pair, st in s["timing_contended_report"].items():
        if st["n"]:
            print(f"  contended timing {pair:<10} n={st['n']:<6} max|dt|={st['max_abs_ns']} ns "
                  f"mean|dt|={st['mean_abs_ns']} ns (report only)")
    print(f"summary: {out / 'summary.json'}")
    return 1 if s["divergences_total"] else 0
