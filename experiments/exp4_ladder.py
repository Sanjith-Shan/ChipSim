"""Experiment 4: bring-up ladder reliability and time to diagnosis (build host only).

  1. N consecutive `python -m harness ladder` runs (default 20), each writing
     results/ladder/<ts>/summary.json; then `python -m harness report <those dirs> --aggregate`
     for pass rate and per-stage wall time (mean/min/max). The script also keeps every run's
     per-stage status and time.
  2. `python -m harness inject --all` (unless --no-inject): every planted model mutation and
     device fault -> catching stage, detection time, triage pointer; plus an excerpt of one
     real triage bundle.

    python3 -m experiments.exp4_ladder [--quick] [--runs 20] [--no-inject]
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

from experiments.common import REPO, run, write_result

sys.path.insert(0, str(REPO))
from harness.summary import aggregate  # noqa: E402  (read-only use of the harness's own code)


def new_dirs(parent: Path, before: set[str]) -> list[Path]:
    return sorted(p for p in parent.iterdir() if p.is_dir() and p.name not in before) \
        if parent.exists() else []


def snapshot(parent: Path) -> set[str]:
    return {p.name for p in parent.iterdir()} if parent.exists() else set()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--quick", action="store_true", help="2 ladder runs, no inject")
    ap.add_argument("--runs", type=int, default=20)
    ap.add_argument("--no-inject", action="store_true")
    ap.add_argument("--ladder-args", default="", help="extra args for `harness ladder`")
    args = ap.parse_args()
    runs = 2 if args.quick else args.runs
    py = sys.executable
    ladder_root = REPO / "results" / "ladder"
    ladders = []
    for k in range(runs):
        before = snapshot(ladder_root)
        t0 = time.monotonic()
        p = run([py, "-m", "harness", "ladder", *args.ladder_args.split()])
        wall = time.monotonic() - t0
        dirs = new_dirs(ladder_root, before)
        entry = {"run": k + 1, "rc": p.returncode, "host_wall_s": round(wall, 1),
                 "dir": str(dirs[-1].relative_to(REPO)) if dirs else None,
                 "stdout_tail": p.stdout[-1500:]}
        if dirs and (dirs[-1] / "summary.json").exists():
            s = json.loads((dirs[-1] / "summary.json").read_text())
            entry.update(status=s["status"], duration_s=s["duration_s"],
                         first_failure=s["first_failure"], loadavg=s["host"].get("loadavg"),
                         stages=[{"stage": d["stage"], "status": d["status"],
                                  "duration_s": d["duration_s"], "reason": d.get("reason", ""),
                                  "counts": d.get("counts")} for d in s["stages"]])
        ladders.append(entry)
        print(f"ladder {k + 1}/{runs}: rc={p.returncode} {entry.get('status')} {wall:.0f}s",
              flush=True)
    sums = [json.loads((REPO / e["dir"] / "summary.json").read_text())
            for e in ladders if e["dir"] and (REPO / e["dir"] / "summary.json").exists()]
    rep = run([py, "-m", "harness", "report", *[e["dir"] for e in ladders if e["dir"]],
               "--aggregate"])
    data = {"runs": runs, "ladders": ladders,
            "passed_end_to_end": sum(s["status"] == "pass" for s in sums),
            "aggregate": aggregate(sums), "report_markdown": rep.stdout,
            "report_rc": rep.returncode}

    if not (args.quick or args.no_inject):
        inj_root = REPO / "results" / "inject"
        before = snapshot(inj_root)
        t0 = time.monotonic()
        p = run([py, "-m", "harness", "inject", "--all"], timeout=4 * 3600)
        dirs = new_dirs(inj_root, before)
        inj = {"rc": p.returncode, "host_wall_s": round(time.monotonic() - t0, 1),
               "stdout_tail": p.stdout[-4000:], "stderr_tail": p.stderr[-2000:],
               "dir": str(dirs[-1].relative_to(REPO)) if dirs else None}
        if dirs and (dirs[-1] / "inject.json").exists():
            rows = json.loads((dirs[-1] / "inject.json").read_text())
            inj["rows"] = rows
            # Real triage bundles: the first .md one (guest stages) and the first cross-check one.
            ex = []
            for want in ("md", "dir"):
                for r in rows:
                    t = r.get("triage") or ""
                    tp = REPO / t if t else None
                    if not tp or not tp.exists():
                        continue
                    f = tp if (want == "md" and tp.is_file()) else (tp / "report.txt" if tp.is_dir() and want == "dir" else None)
                    if f and f.is_file():
                        ex.append({"scenario": r["scenario"], "path": str(f.relative_to(REPO)),
                                   "text": f.read_text(errors="replace")[:4000]})
                        break
            inj["triage_excerpts"] = ex
        data["inject"] = inj
    write_result("exp4_ladder", data, args.quick)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
