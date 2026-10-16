"""Console parsing: boot-stage banners, bare-metal verdicts, test-line counts.

Pure functions over timestamped console lines, so they are tested with canned logs
(harness/tests/data/) and reused live by the QEMU launcher and the triage report.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Iterable, Sequence


@dataclass(frozen=True)
class ConsoleLine:
    t: float   # host seconds since QEMU was started
    text: str  # cleaned: no ANSI escapes, no carriage returns


@dataclass(frozen=True)
class Banner:
    key: str
    label: str
    pattern: re.Pattern[str]
    required: bool = True  # optional banners are timed when present but never fail a boot


def _b(key: str, label: str, rx: str, required: bool = True) -> Banner:
    return Banner(key, label, re.compile(rx), required)


# The boot chain, in the order the stages must appear (boot/README.md, docs/BOOT.md).
BOOT_BANNERS: tuple[Banner, ...] = (
    _b("bl1", "TF-A BL1 (EL3)", r"NOTICE:\s+BL1: v\d"),
    _b("bl2", "TF-A BL2 (S-EL1)", r"NOTICE:\s+BL2: v\d"),
    _b("bl31", "TF-A BL31 (EL3 runtime)", r"NOTICE:\s+BL31: v\d"),
    _b("uboot", "U-Boot (BL33, EL2)", r"^U-Boot \d{4}\.\d{2}"),
    _b("script", "U-Boot boot script", r"^## Executing script at 40c00000", False),
)
BAREMETAL_BANNERS: tuple[Banner, ...] = BOOT_BANNERS + (
    _b("baremetal", "bare-metal test entry", r"^ChipSim bare-metal DMA test"),
    _b("verdict", "bare-metal verdict", r"^CHIPSIM-BAREMETAL: (PASS|FAIL)"),
)
LINUX_BANNERS: tuple[Banner, ...] = BOOT_BANNERS + (
    _b("linux", "Linux (EL1)", r"Linux version \d+\.\d+"),
    _b("init", "userspace init", r"(Run /init as init process|Freeing unused kernel memory)", False),
    _b("shell", "root shell (CHIPSIM-BOOT-OK)", r"CHIPSIM-BOOT-OK"),
)

VERDICT_RX = re.compile(r"CHIPSIM-BAREMETAL: (PASS|FAIL) \((\d+)(?:/(\d+)| tests)\)")
TEST_OK_RX = re.compile(r"^\[ OK \] (\S+)")
TEST_FAIL_RX = re.compile(r"^\[FAIL\] (\S+?):? (.*)$")


@dataclass
class StageHit:
    key: str
    label: str
    t: float
    line_no: int
    text: str


@dataclass
class Timeline:
    """Which banners appeared, when, and whether in the expected order."""
    expected: tuple[Banner, ...]
    hits: list[StageHit] = field(default_factory=list)

    @property
    def seen(self) -> list[str]:
        return [h.key for h in self.hits]

    @property
    def missing(self) -> list[str]:
        got = set(self.seen)
        return [b.key for b in self.expected if b.required and b.key not in got]

    @property
    def in_order(self) -> bool:
        order = [b.key for b in self.expected]
        idx = [order.index(k) for k in self.seen]
        return idx == sorted(idx)

    @property
    def last(self) -> StageHit | None:
        return self.hits[-1] if self.hits else None

    def label_of(self, key: str) -> str:
        return next(b.label for b in self.expected if b.key == key)

    def stage_times(self) -> list[dict[str, object]]:
        """Per stage: when its banner appeared and how long until the next banner."""
        rows: list[dict[str, object]] = []
        for i, h in enumerate(self.hits):
            nxt = self.hits[i + 1].t if i + 1 < len(self.hits) else None
            rows.append({"stage": h.key, "label": h.label, "t_s": round(h.t, 3),
                         "duration_s": round(nxt - h.t, 3) if nxt is not None else None})
        return rows


def parse_timeline(lines: Iterable[ConsoleLine], banners: Sequence[Banner]) -> Timeline:
    """First occurrence of every banner. Feeding a growing log again is cheap and idempotent."""
    tl = Timeline(tuple(banners))
    pending = list(banners)
    for n, line in enumerate(lines):
        for b in pending:
            if b.pattern.search(line.text):
                tl.hits.append(StageHit(b.key, b.label, line.t, n, line.text))
                pending.remove(b)
                break
    return tl


@dataclass
class Verdict:
    passed: bool
    run: int
    failed: int
    line: str


def parse_verdict(text: str) -> Verdict | None:
    """`CHIPSIM-BAREMETAL: PASS (32 tests)` or `CHIPSIM-BAREMETAL: FAIL (3/32)` (failed/run)."""
    m = VERDICT_RX.search(text)
    if not m:
        return None
    if m[1] == "PASS":
        return Verdict(True, int(m[2]), 0, m[0])
    return Verdict(False, int(m[3]), int(m[2]), m[0])


@dataclass
class TestLines:
    ok: list[str] = field(default_factory=list)
    failed: list[tuple[str, str]] = field(default_factory=list)  # (name, reason)
    first_fail_t: float | None = None


def parse_test_lines(lines: Iterable[ConsoleLine]) -> TestLines:
    """`[ OK ] name` / `[FAIL] name: reason` lines of the bare-metal test runner."""
    out = TestLines()
    for line in lines:
        if m := TEST_OK_RX.match(line.text):
            out.ok.append(m[1])
        elif m := TEST_FAIL_RX.match(line.text):
            out.failed.append((m[1], m[2]))
            if out.first_fail_t is None:
                out.first_fail_t = line.t
    return out


STAMP_FMT = "{t:10.3f} | {text}"
_STAMP_RX = re.compile(r"^\s*(\d+\.\d+) \| (.*)$")


def format_line(line: ConsoleLine) -> str:
    """How the launcher writes console.log: host seconds since QEMU start, then the text.
    (Not '[ 1.234]': that would be ambiguous with the kernel's own printk stamps.)"""
    return STAMP_FMT.format(t=line.t, text=line.text)


def lines_from_text(text: str, dt: float = 0.0) -> list[ConsoleLine]:
    """Log text -> ConsoleLines. Lines in the console.log format keep their time; others
    (a raw capture) get i * dt."""
    out = []
    for i, raw in enumerate(text.splitlines()):
        raw = raw.rstrip("\r")
        if m := _STAMP_RX.match(raw):
            out.append(ConsoleLine(float(m[1]), m[2]))
        else:
            out.append(ConsoleLine(i * dt, raw))
    return out
