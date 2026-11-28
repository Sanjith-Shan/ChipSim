"""Experiment 1: model agreement over directed + seeded random vectors.

Steps (each one an existing tool, nothing re-implemented):
  1. `python -m vectors.gen --seed S --count N --profile mixed --out <work>/random`
     (mixed: vector i is contended when i%4==3, leftover when i%8==5, else single)
  2. `python -m vectors.compile vectors/directed/*.yaml --out <work>/directed`
  3. `python -m vectors.coverage <work>/directed <work>/random --json <work>/coverage.json`
  4. `python -m harness.crosscheck --models M --vectors vectors/directed --vectors <work>/random
      -j J --out <work>/crosscheck`
and condenses the outputs into one JSON: vector counts by class, coverage, divergences,
timing agreement per model pair, plus the cross-check's history as logged in docs/bugs/*.md
(HISTORY below: one row per real entry, with its id; nothing added).

    python3 -m experiments.exp1_agreement [--quick] --count N --seed S [--models ...] [-j 3]
"""

from __future__ import annotations

import argparse
import collections
import json
import sys
import time
from pathlib import Path

from experiments.common import REPO, out_dir, run, write_result

ALL_MODELS = "spec-py,qemu,sc-lt,sc-at,rtl"

# Every real finding in docs/bugs/*.md whose "caught by" is the multi-model cross-check
# (including its report-only timing statistics). Entries about the same root cause logged in
# two files are one row, citing both.
HISTORY = [
    {"ids": ["rtl.md bug 7"], "class": "runner bug", "model": "rtl",
     "what": "chipsim_rtl_vec charged register-access cycles while idle: 25 of 29 directed vectors diverged"},
    {"ids": ["rtl.md bug 8"], "class": "runner bug", "model": "rtl",
     "what": "P line values in 0x hex rejected (s5_1_latency_params)"},
    {"ids": ["rtl.md bug 9", "systemc.md A6"], "class": "runner bug", "model": "rtl",
     "what": "runner treated the engine as idle while a leftover burst drained, hiding those cycles"},
    {"ids": ["rtl.md bug 10"], "class": "runner bug", "model": "rtl",
     "what": "reported clock went backwards after a drain (rand_leftover_s1_00022, 50 ns early)"},
    {"ids": ["systemc.md S4"], "class": "model bug", "model": "sc-at",
     "what": "a burst granted at the abort instant was kept as a leftover burst (up to 170 ns late)"},
    {"ids": ["systemc.md A1", "rtl.md ambiguity 5", "REGISTERS.md changelog"], "class": "spec ambiguity",
     "model": "spec",
     "what": "bus occupancy of an aborted burst; s2_2_start_gating 6830 vs 6730 ns -> spec 5.2 'Leftover bursts'"},
    {"ids": ["systemc.md S5", "vectors.md observation 1", "systemc.md A2", "REGISTERS.md changelog (5.2 round-robin)"],
     "class": "model bug", "also": "exposed a spec ambiguity, resolved by pinning the 5.2 round-robin rule",
     "model": "sc-at",
     "what": "a START at instant T lost arbitration to a request granted earlier in T (contended report sc-at:rtl max 320 / 490 ns on seeds 7 / 11)"},
    {"ids": ["experiments.md X1", "qemu.md Q5", "CONTRACT.md (RAM zero at vector start)"],
     "class": "runner bug", "also": "exposed a contract gap (initial RAM contents), closed in CONTRACT.md",
     "model": "qemu",
     "what": "qemu/run_vec.py left the virt device tree at 0x4000_0000: 2 of 2500 seed-2027 vectors qemu-only MR mismatches"},
    {"ids": ["vectors.md bug 8"], "class": "vector/generator bug", "model": "vectors",
     "what": "directed vectors restarted inside a leftover-burst window without being classified as such"},
    {"ids": ["vectors.md bug 10", "rtl.md ambiguity 11"], "class": "vector/generator bug", "model": "vectors",
     "what": "one-write-per-instant rule ignored the leftover drain: 5 of 2000 seed-7 vectors rtl-only 20-60 ns late"},
    {"ids": ["vectors.md bug 11"], "class": "vector/generator bug", "model": "vectors",
     "what": "contended vectors started channels with several writes at one instant (sc-at vs rtl report up to 540 ns)"},
    {"ids": ["vectors.md bug 12"], "class": "vector/generator bug", "model": "vectors (spec model taint tracking)",
     "what": "undefined bytes not propagated through later copies: 2 + 3 leftover vectors with rtl-only MR mismatches (seeds 7, 11)"},
]
# Not counted (caught by something else): harness inject mutations (planted, 6/6 caught by the
# cross-check stage, see experiment 4), vectors.md bugs 1-7 and 9 (review, pytest, compile
# --check), qemu.md Q4 (qtest), systemc.md S1-S3 (CTest).


def sh(cmd: list[str], log: Path) -> int:
    t0 = time.monotonic()
    p = run(cmd)
    log.write_text(f"$ {' '.join(cmd)}\nrc={p.returncode} {time.monotonic() - t0:.1f}s\n"
                   f"--- stdout\n{p.stdout}\n--- stderr\n{p.stderr}\n")
    print(f"rc={p.returncode} {time.monotonic() - t0:.1f}s: {' '.join(cmd)}", flush=True)
    return p.returncode


def vector_classes(dirs: dict[str, Path]) -> dict:
    out: dict = {}
    for origin, d in dirs.items():
        c = collections.Counter()
        for vec in sorted(d.glob("*.vec")):
            side = vec.with_name(vec.stem + ".expect.json")
            sc = json.loads(side.read_text()) if side.exists() else {}
            if sc.get("profile") == "contended":
                c["contended"] += 1
            elif sc.get("leftover_restarts"):
                c["leftover"] += 1
            else:
                c["single"] += 1
        out[origin] = dict(c)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--quick", action="store_true", help="50 random vectors")
    ap.add_argument("--count", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--models", default=ALL_MODELS)
    ap.add_argument("-j", type=int, default=3)
    ap.add_argument("--tag", default="", help="suffix for the output JSON name")
    args = ap.parse_args()
    count = 50 if args.quick else args.count
    work = out_dir() / f"exp1-{args.tag or 'run'}-s{args.seed}-n{count}"
    work.mkdir(parents=True, exist_ok=True)
    py = sys.executable
    t0 = time.monotonic()
    rc_gen = sh([py, "-m", "vectors.gen", "--seed", str(args.seed), "--count", str(count),
                 "--profile", "mixed", "--out", str(work / "random")], work / "gen.log")
    rc_comp = sh([py, "-m", "vectors.compile", *map(str, sorted((REPO / "vectors/directed").glob("*.yaml"))),
                  "--out", str(work / "directed")], work / "compile.log")
    rc_cov = sh([py, "-m", "vectors.coverage", str(work / "directed"), str(work / "random"),
                 "--json", str(work / "coverage.json")], work / "coverage.log")
    t1 = time.monotonic()
    rc_xc = sh([py, "-m", "harness.crosscheck", "--models", args.models,
                "--vectors", "vectors/directed", "--vectors", str(work / "random"),
                "-j", str(args.j), "--out", str(work / "crosscheck")], work / "crosscheck.log")
    xc_s = time.monotonic() - t1
    summ = json.loads((work / "crosscheck" / "summary.json").read_text())
    cov = json.loads((work / "coverage.json").read_text())
    hist_counts = collections.Counter(h["class"] for h in HISTORY)
    data = {
        "seed": args.seed, "count": count, "models": args.models.split(","),
        "return_codes": {"gen": rc_gen, "compile": rc_comp, "coverage": rc_cov, "crosscheck": rc_xc},
        "crosscheck_wall_s": round(xc_s, 1), "total_wall_s": round(time.monotonic() - t0, 1),
        "vector_classes": vector_classes({"directed": work / "directed", "random": work / "random"}),
        "coverage": {k: cov[k] for k in ("vectors", "bins", "hit", "percent", "missing",
                                         "missing_random_closable")},
        "crosscheck": {k: summ[k] for k in ("command", "reference_model", "vectors",
                                            "vectors_contended", "vectors_leftover_restart",
                                            "vectors_clean", "runs", "runs_excluded_by_vector",
                                            "divergences_total", "divergences_by_class",
                                            "wall_time", "timing_single_channel",
                                            "timing_contended_report", "timing_leftover_report")},
        "divergences": summ["divergences"][:200],
        "history": HISTORY, "history_counts": dict(hist_counts),
        "work_dir": str(work),
    }
    write_result(f"exp1_agreement{('-' + args.tag) if args.tag else ''}", data, args.quick)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
