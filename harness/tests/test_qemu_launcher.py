"""The launcher's two clocks and its outcome classification, with a scripted fake guest."""

import sys
from pathlib import Path

from harness.console import BAREMETAL_BANNERS, VERDICT_RX, parse_timeline
from harness.qemu import QemuRun
from harness.stages import GUEST_FAIL

FAKE = [sys.executable, str(Path(__file__).parent / "fake_guest.py")]


def run(tmp: Path, scenario: str, wall: float = 20, idle: float = 20) -> QemuRun:
    r = QemuRun([*FAKE, scenario], tmp / scenario, wall_timeout=wall, idle_timeout=idle)
    r.start()
    return r


def test_match(tmp_path: Path) -> None:
    r = run(tmp_path, "pass")
    ev = r.expect({"verdict": VERDICT_RX}, fail=GUEST_FAIL)
    r.stop()
    assert ev.kind == "match" and ev.match is not None and "PASS (32 tests)" in ev.match[0]
    tl = parse_timeline(r.lines, BAREMETAL_BANNERS)
    assert tl.seen == ["bl1", "uboot", "verdict"]
    log = (tmp_path / "pass" / "console.log").read_text()
    assert " | U-Boot 2026.10" in log and "command.txt" not in log


def test_silence_is_a_hang(tmp_path: Path) -> None:
    r = run(tmp_path, "hang", wall=20, idle=1.0)
    ev = r.expect({"verdict": VERDICT_RX})
    r.stop()
    assert ev.kind == "idle" and 1.0 <= ev.t < 5
    assert r.lines[-1].text == "[ RUN ] abort/ch0"


def test_output_without_progress_is_a_wall_timeout(tmp_path: Path) -> None:
    r = run(tmp_path, "chatty", wall=1.5, idle=1.0)
    ev = r.expect({"verdict": VERDICT_RX})
    r.stop()
    assert ev.kind == "wall"


def test_exit_before_verdict(tmp_path: Path) -> None:
    r = run(tmp_path, "crash")
    ev = r.expect({"verdict": VERDICT_RX})
    r.stop()
    assert ev.kind == "exit" and r.exit_code == 3


def test_failure_pattern_wins(tmp_path: Path) -> None:
    r = run(tmp_path, "panic")
    ev = r.expect({"shell": "CHIPSIM-BOOT-OK"}, fail=GUEST_FAIL)
    r.stop()
    assert ev.kind == "fail" and ev.key == "kernel panic"
