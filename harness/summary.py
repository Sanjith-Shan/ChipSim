"""summary.json (schema in harness/README.md), the stdout table, and markdown reports.

`harness report DIR...` finds every summary.json under the given directories, renders each
as markdown, and aggregates repeated ladder runs into pass rate and mean/min/max wall time
per stage.
"""

from __future__ import annotations

import datetime as dt
import json
import statistics
from pathlib import Path
from typing import Any, Iterable, Sequence

from harness.common import git_info, host_info, rel, versions
from harness.ladder import first_failure
from harness.result import NOT_RUN, PASS, SKIP, StageResult

SCHEMA = 1


def build_summary(suite: str, run_dir: Path, results: Sequence[StageResult], started: dt.datetime,
                  duration_s: float, context: dict[str, Any] | None = None,
                  env: dict[str, Any] | None = None) -> dict[str, Any]:
    """env: git/versions/host facts; computed when not given (tests pass a fixed one)."""
    env = env if env is not None else {"git": git_info(), "versions": versions(),
                                       "host": host_info()}
    bad = first_failure(results)
    return {
        "schema": SCHEMA,
        "suite": suite,
        "status": "pass" if bad is None else "fail",
        "first_failure": None if bad is None else {
            "stage": bad.stage, "status": bad.status, "reason": bad.reason, "triage": bad.triage},
        "started_utc": started.strftime("%Y-%m-%dT%H:%M:%SZ"),
        "duration_s": round(duration_s, 3),
        "run_dir": rel(run_dir),
        "context": context or {},
        **env,
        "stages": [r.to_json() for r in results],
    }


def write_summary(run_dir: Path, summary: dict[str, Any]) -> Path:
    path = run_dir / "summary.json"
    path.write_text(json.dumps(summary, indent=2) + "\n")
    return path


def load_summaries(paths: Iterable[Path]) -> list[tuple[Path, dict[str, Any]]]:
    """summary.json files given directly or found under directories, oldest first.
    Cross-check outputs nested inside a ladder run (crosscheck/out/summary.json) are skipped:
    only harness summaries (with a 'stages' list) are reports."""
    found: list[Path] = []
    for p in paths:
        if p.is_file():
            found.append(p)
        elif p.is_dir():
            found += sorted(p.rglob("summary.json"))
    out = []
    for f in found:
        try:
            data = json.loads(f.read_text())
        except (OSError, json.JSONDecodeError):
            continue
        if isinstance(data, dict) and "stages" in data:
            out.append((f, data))
    out.sort(key=lambda fd: fd[1].get("started_utc", ""))
    return out


# ---- rendering ------------------------------------------------------------------------------
def _fmt_counts(c: dict[str, Any]) -> str:
    return " ".join(f"{k}={v}" for k, v in c.items())


def table(results: Sequence[StageResult], labels: dict[str, str] | None = None) -> str:
    """Fixed-width table for stdout."""
    labels = labels or {}
    rows = [("step", "stage", "status", "time", "detail")]
    for r in results:
        detail = r.reason if r.status not in (PASS, SKIP) else _fmt_counts(r.counts)
        rows.append((labels.get(r.stage, ""), r.stage, r.status.upper(),
                     f"{r.duration_s:7.1f}s" if r.status != NOT_RUN else "      -",
                     detail[:110]))
    w = [max(len(row[i]) for row in rows) for i in range(4)]
    return "\n".join(f"{a:<{w[0]}}  {b:<{w[1]}}  {c:<{w[2]}}  {d:>{w[3]}}  {e}"
                     for a, b, c, d, e in rows)


def markdown(summary: dict[str, Any], path: Path | None = None) -> str:
    stages = [StageResult.from_json(s) for s in summary["stages"]]
    head = (f"### {summary['suite']} {summary['started_utc']}: **{summary['status'].upper()}** "
            f"({summary['duration_s']:.1f} s)")
    md = [head, ""]
    git = summary.get("git", {})
    host = summary.get("host", {})
    md.append(f"commit `{(git.get('commit') or 'unknown')[:12]}`, host {host.get('cpus')} CPUs / "
              f"{host.get('mem_gib')} GiB, python {host.get('python')}"
              + (f", summary `{rel(path)}`" if path else ""))
    md += ["", "| Stage | Status | Time (s) | Counts | Detail |", "|---|---|---|---|---|"]
    for r in stages:
        detail = r.reason.replace("|", "\\|")
        if r.triage:
            detail += f" (triage: `{r.triage}`)"
        md.append(f"| {r.stage} | {r.status} | "
                  f"{'-' if r.status == NOT_RUN else f'{r.duration_s:.1f}'} | "
                  f"{_fmt_counts(r.counts)} | {detail} |")
    timed = [r for r in stages if r.metrics.get("boot_stages")]
    boot = next((r for r in timed if r.stage == "boot"), timed[0] if timed else None)
    if boot:
        md += ["", f"Boot timeline ({boot.stage} stage, host seconds since QEMU start):", "",
               "| Boot stage | t (s) | until next banner (s) |", "|---|---|---|"]
        for b in boot.metrics["boot_stages"]:
            until = "-" if b["duration_s"] is None else f"{b['duration_s']:.2f}"
            md.append(f"| {b['label']} | {b['t_s']:.2f} | {until} |")
    return "\n".join(md) + "\n"


def aggregate(summaries: Sequence[dict[str, Any]]) -> list[dict[str, Any]]:
    """Per stage over N runs: runs, passes, pass rate, mean/min/max time of the runs that ran."""
    order: list[str] = []
    per: dict[str, list[StageResult]] = {}
    for s in summaries:
        for d in s["stages"]:
            r = StageResult.from_json(d)
            if r.stage not in per:
                order.append(r.stage)
                per[r.stage] = []
            per[r.stage].append(r)
    rows = []
    for name in order:
        rs = per[name]
        ran = [r for r in rs if r.status != NOT_RUN]
        times = [r.duration_s for r in ran]
        passes = sum(r.status == PASS for r in rs)
        rows.append({"stage": name, "runs": len(rs), "ran": len(ran), "passed": passes,
                     "pass_rate": round(passes / len(rs), 3) if rs else 0.0,
                     "mean_s": round(statistics.fmean(times), 2) if times else None,
                     "min_s": round(min(times), 2) if times else None,
                     "max_s": round(max(times), 2) if times else None})
    return rows


def aggregate_markdown(summaries: Sequence[dict[str, Any]]) -> str:
    rows = aggregate(summaries)
    ok = sum(s["status"] == "pass" for s in summaries)
    md = [f"### Aggregate over {len(summaries)} runs: {ok}/{len(summaries)} passed end to end", "",
          "| Stage | Runs | Passed | Pass rate | Mean (s) | Min (s) | Max (s) |",
          "|---|---|---|---|---|---|---|"]

    def f(x: float | None) -> str:
        return "-" if x is None else f"{x:.1f}"

    for r in rows:
        md.append(f"| {r['stage']} | {r['runs']} | {r['passed']} | {100 * r['pass_rate']:.0f}% | "
                  f"{f(r['mean_s'])} | {f(r['min_s'])} | {f(r['max_s'])} |")
    return "\n".join(md) + "\n"


def report(paths: Sequence[Path], aggregate_only: bool = False) -> str:
    found = load_summaries(paths)
    if not found:
        return "no summary.json found\n"
    parts = []
    if not aggregate_only:
        parts += [markdown(s, p) for p, s in found]
    ladders = [s for _, s in found if s.get("suite") == "ladder"]
    if len(ladders) > 1 or aggregate_only:
        parts.append(aggregate_markdown(ladders or [s for _, s in found]))
    return "\n".join(parts)
