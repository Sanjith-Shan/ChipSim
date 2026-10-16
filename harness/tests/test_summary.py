"""summary.json construction, markdown rendering and aggregation over N ladder runs."""

import datetime as dt
import json
from pathlib import Path

from harness.result import FAIL, NOT_RUN, PASS, StageResult
from harness.summary import (aggregate, build_summary, load_summaries, markdown, report, table,
                             write_summary)

ENV = {"git": {"commit": "abc123", "dirty": False, "source": "test"},
       "versions": {"QEMU_TAG": "v11.1.4"}, "host": {"cpus": 4, "mem_gib": 9.7, "python": "3.12"}}
T0 = dt.datetime(2026, 12, 4, 10, 0, tzinfo=dt.timezone.utc)


def ladder_run(tmp: Path, n: int, boot_status: str, boot_s: float) -> Path:
    d = tmp / f"run{n}"
    d.mkdir()
    res = [StageResult("spec", PASS, 1.5, counts={"steps": 3}),
           StageResult("boot", boot_status, boot_s, "" if boot_status == PASS else "hang: no output",
                       metrics={"boot_stages": [{"stage": "bl1", "label": "TF-A BL1 (EL3)",
                                                 "t_s": 0.14, "duration_s": 0.05}]}),
           StageResult("linux", PASS if boot_status == PASS else NOT_RUN, 10.0 if boot_status == PASS else 0)]
    write_summary(d, build_summary("ladder", d, res, T0 + dt.timedelta(minutes=n), 20.0, env=ENV))
    return d


def test_summary_schema(tmp_path: Path) -> None:
    d = ladder_run(tmp_path, 1, FAIL, 30.0)
    s = json.loads((d / "summary.json").read_text())
    assert s["schema"] == 1 and s["suite"] == "ladder" and s["status"] == "fail"
    assert s["first_failure"]["stage"] == "boot"
    assert s["started_utc"] == "2026-12-04T10:01:00Z"
    assert [x["stage"] for x in s["stages"]] == ["spec", "boot", "linux"]
    assert s["versions"]["QEMU_TAG"] == "v11.1.4" and s["git"]["commit"] == "abc123"
    assert StageResult.from_json(s["stages"][0]).counts == {"steps": 3}


def test_aggregate(tmp_path: Path) -> None:
    for i, (st, t) in enumerate([(PASS, 10.0), (PASS, 20.0), (FAIL, 30.0)]):
        ladder_run(tmp_path, i, st, t)
    found = load_summaries([tmp_path])
    assert len(found) == 3
    rows = {r["stage"]: r for r in aggregate([s for _, s in found])}
    assert rows["boot"]["pass_rate"] == round(2 / 3, 3)
    assert (rows["boot"]["mean_s"], rows["boot"]["min_s"], rows["boot"]["max_s"]) == (20.0, 10.0, 30.0)
    assert rows["linux"]["ran"] == 2 and rows["linux"]["passed"] == 2


def test_load_skips_non_harness_json(tmp_path: Path) -> None:
    d = ladder_run(tmp_path, 1, PASS, 5.0)
    (d / "crosscheck" / "out").mkdir(parents=True)
    (d / "crosscheck" / "out" / "summary.json").write_text(json.dumps({"vectors": 29}))
    assert len(load_summaries([tmp_path])) == 1


def test_markdown_and_report(tmp_path: Path) -> None:
    ladder_run(tmp_path, 1, FAIL, 30.0)
    ladder_run(tmp_path, 2, PASS, 12.0)
    md = report([tmp_path])
    assert "| boot | hang" not in md  # status column holds the status, not the reason
    assert "| boot | fail | 30.0 |" in md
    assert "Aggregate over 2 runs: 1/2 passed end to end" in md
    assert "TF-A BL1 (EL3)" in md
    one = markdown(json.loads((tmp_path / "run2" / "summary.json").read_text()))
    assert "Aggregate" not in one and "PASS" in one


def test_table_shows_reason_for_failures() -> None:
    out = table([StageResult("spec", PASS, 1.0, counts={"steps": 3}),
                 StageResult("smoke", FAIL, 2.0, "qtest aborted"),
                 StageResult("qtest", NOT_RUN, reason="blocked by smoke")], {"spec": "0"})
    lines = out.splitlines()
    assert "steps=3" in lines[1] and "qtest aborted" in lines[2] and "blocked by smoke" in lines[3]
