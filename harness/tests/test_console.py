"""Console parsing against real captured logs (harness/tests/data/)."""

from pathlib import Path

from harness.common import clean_console
from harness.console import (BAREMETAL_BANNERS, LINUX_BANNERS, ConsoleLine, format_line,
                             lines_from_text, parse_test_lines, parse_timeline, parse_verdict)

DATA = Path(__file__).parent / "data"


def test_baremetal_boot_banners_in_order() -> None:
    # Real capture: TF-A -> U-Boot -> bare-metal test on a QEMU without the DMA block.
    lines = lines_from_text((DATA / "boot_baremetal_nodev.log").read_text(), dt=0.01)
    tl = parse_timeline(lines, BAREMETAL_BANNERS)
    assert tl.seen == ["bl1", "bl2", "bl31", "uboot", "script", "baremetal", "verdict"]
    assert tl.in_order and not tl.missing
    rows = tl.stage_times()
    assert rows[0]["stage"] == "bl1" and rows[-1]["duration_s"] is None


def test_verdict_and_test_lines_from_real_log() -> None:
    text = (DATA / "boot_baremetal_nodev.log").read_text()
    v = parse_verdict(text)
    assert v is not None and not v.passed and (v.failed, v.run) == (29, 32)
    tests = parse_test_lines(lines_from_text(text))
    assert tests.failed[0] == ("dma_probe", tests.failed[0][1])
    assert "no DMA block" in tests.failed[0][1]
    assert len(tests.failed) == 29


def test_verdict_pass() -> None:
    v = parse_verdict("CHIPSIM-BAREMETAL: PASS (32 tests)")
    assert v is not None and v.passed and v.run == 32 and v.failed == 0
    assert parse_verdict("no verdict here") is None


def test_stamped_console_keeps_host_times() -> None:
    lines = lines_from_text((DATA / "console_baremetal_stamped.log").read_text())
    tl = parse_timeline(lines, BAREMETAL_BANNERS)
    assert tl.last is not None and tl.last.key == "baremetal"
    assert tl.missing == ["verdict"]
    t = {h.key: h.t for h in tl.hits}
    assert 0 < t["bl1"] <= t["bl31"] <= t["uboot"] < t["baremetal"]


def test_kernel_printk_stamp_is_not_a_host_stamp() -> None:
    (line,) = lines_from_text("[    0.000000] Linux version 6.18.66 (x@y) #1 SMP")
    assert line.text.startswith("[    0.000000] Linux version")


LINUX_LOG = """\
NOTICE:  BL1: v2.16.0(release):v2.16.0
NOTICE:  BL2: v2.16.0(release):v2.16.0
NOTICE:  BL31: v2.16.0(release):v2.16.0
U-Boot 2026.10 (Dec 04 2026 - 10:26:40 -0800)
## Executing script at 40c00000
[    0.000000] Linux version 6.18.66 (builder@host) #1 SMP PREEMPT
[    1.234567] Run /init as init process
CHIPSIM-BOOT-OK 6.18.66
"""


def test_linux_banners() -> None:
    tl = parse_timeline(lines_from_text(LINUX_LOG, dt=1.0), LINUX_BANNERS)
    assert tl.seen == ["bl1", "bl2", "bl31", "uboot", "script", "linux", "init", "shell"]
    assert tl.in_order and not tl.missing


def test_out_of_order_and_missing() -> None:
    swapped = "U-Boot 2026.10 (x)\nNOTICE:  BL31: v2.16.0\n"
    tl = parse_timeline(lines_from_text(swapped), LINUX_BANNERS)
    assert not tl.in_order
    assert tl.missing == ["bl1", "bl2", "linux", "shell"]  # optional banners never "missing"


def test_clean_console() -> None:
    assert clean_console("\x1b[2K\rHit any key to stop autoboot: 0\r") == "Hit any key to stop autoboot: 0"
    assert clean_console("Loading...\rLoading... OK\r") == "Loading... OK"


def test_format_roundtrip() -> None:
    line = ConsoleLine(12.345, "CHIPSIM-BOOT-OK 6.18")
    (back,) = lines_from_text(format_line(line))
    assert back == line
