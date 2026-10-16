"""The bring-up ladder: run stages in order, each gating the next, like silicon bring-up.

A stage that does not pass stops the climb (unless keep_going): every later stage is recorded
as not-run, "blocked by <stage>", so a summary always lists the whole ladder and says exactly
where it broke.
"""

from __future__ import annotations

import sys
import time
import traceback
from typing import Callable, Collection, Mapping, Sequence

from harness.result import ERROR, NOT_RUN, Context, StageResult

StageFn = Callable[[Context], StageResult]


def select(order: Sequence[str], first: str | None = None, last: str | None = None) -> list[str]:
    """Stages from `first` to `last` inclusive, in ladder order."""
    for name in (first, last):
        if name is not None and name not in order:
            raise ValueError(f"unknown stage {name!r}; stages: {', '.join(order)}")
    i = order.index(first) if first else 0
    j = order.index(last) if last else len(order) - 1
    if i > j:
        raise ValueError(f"--from {first} comes after --to {last}")
    return list(order[i:j + 1])


def run_stage(fn: StageFn, name: str, ctx: Context) -> StageResult:
    """Run one stage, timing it; a stage that raises is an ERROR result, not a dead harness."""
    t0 = time.monotonic()
    try:
        res = fn(ctx)
    except Exception as e:  # noqa: BLE001  (a harness bug must still produce a summary)
        (ctx.stage_dir(name) / "harness-exception.txt").write_text(traceback.format_exc())
        res = StageResult(name, ERROR, reason=f"harness exception: {type(e).__name__}: {e}")
    if not res.duration_s:
        res.duration_s = round(time.monotonic() - t0, 3)
    return res


def climb(stages: Mapping[str, StageFn], names: Sequence[str], ctx: Context,
          keep_going: bool = False,
          on_result: Callable[[StageResult], None] | None = None,
          tolerate: Collection[str] = ()) -> list[StageResult]:
    """`tolerate`: stages whose failure does not block the climb (used by `inject` for stages
    that already fail on the good build); they are still reported as failed."""
    results: list[StageResult] = []
    blocker: str | None = None
    for name in names:
        if blocker and not keep_going:
            results.append(StageResult(name, NOT_RUN, reason=f"blocked by {blocker}"))
            continue
        if not ctx.quiet:
            print(f"[ladder] {name} ...", file=sys.stderr, flush=True)
        res = run_stage(stages[name], name, ctx)
        results.append(res)
        if on_result:
            on_result(res)
        if not res.ok and blocker is None and name not in tolerate:
            blocker = name
    return results


def first_failure(results: Sequence[StageResult]) -> StageResult | None:
    return next((r for r in results if not r.ok and r.status != NOT_RUN), None)
