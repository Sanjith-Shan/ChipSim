"""Ladder gating with stub stages: stop at the first failure, keep-going, stage selection."""

from pathlib import Path

import pytest

from harness.ladder import climb, first_failure, select
from harness.result import ERROR, FAIL, HANG, NOT_RUN, PASS, Context, StageResult

ORDER = ["spec", "smoke", "baremetal", "boot", "linux"]


def stubs(outcomes: dict[str, str], calls: list[str]):  # type: ignore[no-untyped-def]
    def make(name: str):  # type: ignore[no-untyped-def]
        def fn(ctx: Context) -> StageResult:
            calls.append(name)
            st = outcomes.get(name, PASS)
            if st == "raise":
                raise RuntimeError("boom")
            return StageResult(name, st, 1.0, "" if st == PASS else f"{name} broke")
        return fn
    return {n: make(n) for n in ORDER}


def ctx(tmp_path: Path) -> Context:
    return Context(run_dir=tmp_path, quiet=True)


def test_stops_at_first_failure(tmp_path: Path) -> None:
    calls: list[str] = []
    res = climb(stubs({"baremetal": HANG}, calls), ORDER, ctx(tmp_path))
    assert calls == ["spec", "smoke", "baremetal"]
    assert [r.status for r in res] == [PASS, PASS, HANG, NOT_RUN, NOT_RUN]
    assert res[3].reason == "blocked by baremetal"
    bad = first_failure(res)
    assert bad is not None and bad.stage == "baremetal"


def test_keep_going_runs_everything(tmp_path: Path) -> None:
    calls: list[str] = []
    res = climb(stubs({"smoke": FAIL, "boot": FAIL}, calls), ORDER, ctx(tmp_path), keep_going=True)
    assert calls == ORDER
    bad = first_failure(res)
    assert bad is not None and bad.stage == "smoke"


def test_exception_is_an_error_result(tmp_path: Path) -> None:
    res = climb(stubs({"spec": "raise"}, []), ORDER, ctx(tmp_path))
    assert res[0].status == ERROR and "RuntimeError: boom" in res[0].reason
    assert (tmp_path / "spec" / "harness-exception.txt").exists()
    assert all(r.status == NOT_RUN for r in res[1:])


def test_all_pass(tmp_path: Path) -> None:
    res = climb(stubs({}, []), ORDER, ctx(tmp_path))
    assert first_failure(res) is None


def test_select() -> None:
    assert select(ORDER, "smoke", "boot") == ["smoke", "baremetal", "boot"]
    assert select(ORDER, None, "smoke") == ["spec", "smoke"]
    assert select(ORDER) == ORDER
    with pytest.raises(ValueError):
        select(ORDER, "boot", "smoke")
    with pytest.raises(ValueError):
        select(ORDER, "nope")


def test_tolerated_failure_does_not_block(tmp_path: Path) -> None:
    calls: list[str] = []
    res = climb(stubs({"smoke": FAIL, "boot": FAIL}, calls), ORDER, ctx(tmp_path),
                tolerate={"smoke"})
    assert calls == ["spec", "smoke", "baremetal", "boot"]
    assert [r.status for r in res] == [PASS, FAIL, PASS, FAIL, NOT_RUN]
