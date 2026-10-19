"""Hang and failure triage: turn "the stage timed out" into "hung at EL2 in dma_wait() dma.c:88".

When a guest run fails or hangs, `collect()` stops the VM (it is not killed first) and asks
QEMU over QMP what it sees, then writes a bundle into the run directory:

    triage.md            the report: diagnosis line, CPUs, device registers, trace, console
    console-tail.txt     last 200 console lines
    qmp-status.json      query-status
    registers.txt        `info registers -a` (every CPU)
    device-regs.txt      the DMA register window read through the monitor, decoded
    qtree.txt, mtree.txt the chipsim-dma excerpts of `info qtree` / `info mtree`
    trace-tail.txt       last 200 chipsim_dma_* trace events, decoded by tools.regmap

Symbolization: each CPU's PC (and LR) is matched against the ELF images of the boot chain by
their symbol ranges (`nm -n`), with the load offset each image runs at, then resolved to
function+offset and file:line (`addr2line`). The pure helpers here are unit-tested with a fake
`nm` table (harness/tests/test_triage.py).
"""

from __future__ import annotations

import bisect
import json
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Iterable, Protocol, Sequence

from harness.common import REPO, rel, work_dir
from harness.console import ConsoleLine, Timeline, format_line
from harness.qmp import QMP, QMPError

CROSS = "aarch64-linux-gnu-"
DMA_BASE = 0x0B00_0000
TRACE_PATTERN = r"chipsim_dma_(read|write) offset (0x[0-9a-fA-F]+) [-<]+>? (0x[0-9a-fA-F]+)"

EL_NAMES = {3: "EL3 (secure monitor)", 2: "EL2 (hypervisor)", 1: "EL1 (kernel)", 0: "EL0 (user)"}


# ---- CPU state --------------------------------------------------------------------------
@dataclass
class CpuState:
    cpu: int
    pc: int
    el: int | None
    lr: int | None = None
    pstate: str = ""


_PC_RX = re.compile(r"\bPC=([0-9a-fA-F]{16})")
_LR_RX = re.compile(r"\bX30=([0-9a-fA-F]{16})")
_PSTATE_RX = re.compile(r"PSTATE=([0-9a-fA-F]{8,16})\s+\S{4}\s+(?:NS\s+)?EL(\d)([th])")
_CPU_RX = re.compile(r"^CPU#(\d+)", re.M)


def parse_info_registers(text: str) -> list[CpuState]:
    """`info registers [-a]` on an aarch64 guest -> one CpuState per CPU."""
    parts: list[tuple[int, str]] = []
    marks = list(_CPU_RX.finditer(text))
    if not marks:
        parts = [(0, text)]
    else:
        for i, m in enumerate(marks):
            end = marks[i + 1].start() if i + 1 < len(marks) else len(text)
            parts.append((int(m[1]), text[m.end():end]))
    out = []
    for cpu, body in parts:
        pc = _PC_RX.search(body)
        if not pc:
            continue
        ps = _PSTATE_RX.search(body)
        lr = _LR_RX.search(body)
        out.append(CpuState(cpu, int(pc[1], 16), int(ps[2]) if ps else None,
                            int(lr[1], 16) if lr else None,
                            f"EL{ps[2]}{ps[3]}" if ps else ""))
    return out


# ---- symbol tables ----------------------------------------------------------------------
TEXT_SLACK = 0x1_0000  # the last function's body: nm gives starts, not sizes


@dataclass
class NmTable:
    """`nm -n` output: sorted text symbols, and the span of the image's code.

    The span is the text symbols only (plus TEXT_SLACK after the last one): data and BSS
    symbols can live far away (TF-A BL1 runs from ROM at 0 but its BSS is in secure SRAM
    next to BL2 and BL31), and would make one image swallow the others."""
    addrs: list[int]
    names: list[str]

    @classmethod
    def parse(cls, text: str) -> "NmTable":
        syms: list[tuple[int, str]] = []
        for line in text.splitlines():
            parts = line.split()
            if len(parts) != 3 or parts[1] not in "TtWw":
                continue  # undefined symbols have no address; keep code only
            try:
                syms.append((int(parts[0], 16), parts[2]))
            except ValueError:
                continue
        syms.sort()
        return cls([a for a, _ in syms], [n for _, n in syms])

    @property
    def lo(self) -> int:
        return self.addrs[0] if self.addrs else 0

    @property
    def hi(self) -> int:
        return self.addrs[-1] + TEXT_SLACK if self.addrs else 0

    def contains(self, addr: int) -> bool:
        return bool(self.addrs) and self.lo <= addr < self.hi

    def lookup(self, addr: int) -> tuple[str, int] | None:
        """(symbol, offset) of the text symbol at or below addr."""
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i < 0 or not self.contains(addr):
            return None
        return self.names[i], addr - self.addrs[i]


@dataclass
class Image:
    """An ELF as it runs: `offset` is added to link addresses (relocated U-Boot)."""
    name: str
    elf: Path
    table: NmTable
    offset: int = 0
    note: str = ""

    def contains(self, runtime_addr: int) -> bool:
        return self.table.contains(runtime_addr - self.offset)


@dataclass
class Location:
    addr: int
    image: str = ""
    func: str = ""
    off: int = 0
    file_line: str = ""
    note: str = ""

    def describe(self) -> str:
        if not self.image:
            return f"{self.addr:#x} (outside every known image)"
        s = f"{self.func}()+{self.off:#x}" if self.func else f"{self.addr:#x}"
        if self.file_line and not self.file_line.startswith("??"):
            s += f" {self.file_line}"
        return f"{s} [{self.image}{', ' + self.note if self.note else ''}]"


Addr2Line = Callable[[Path, int], str]


def symbolize(addr: int, images: Sequence[Image], addr2line: Addr2Line | None = None) -> Location:
    """Resolve a runtime address. If several images cover it, the closest symbol wins."""
    best: tuple[int, Image, str] | None = None
    for img in images:
        hit = img.table.lookup(addr - img.offset) if img.contains(addr) else None
        if hit and (best is None or hit[1] < best[0]):
            best = (hit[1], img, hit[0])
    if best is None:
        return Location(addr)
    off, img, func = best
    loc = Location(addr, img.name, func, off, note=img.note)
    if addr2line:
        loc.file_line = addr2line(img.elf, addr - img.offset)
    return loc


def short_source(path_line: str) -> str:
    """'/home/u/chipsim/src/baremetal/dma.c:88 (discriminator 1)' -> 'baremetal/dma.c:88'."""
    path_line = path_line.split(" (")[0]
    for anchor in ("/chipsim/src/", str(REPO) + "/", "/src/linux/", "/src/u-boot/",
                   "/src/tf-a/", "/src/qemu/"):
        if anchor in path_line:
            return path_line.split(anchor, 1)[1]
    return path_line


def real_addr2line(elf: Path, addr: int) -> str:
    tool = shutil.which(CROSS + "addr2line") or shutil.which("addr2line")
    if not tool:
        return ""
    try:
        out = subprocess.run([tool, "-e", str(elf), f"{addr:#x}"], capture_output=True,
                             text=True, timeout=30).stdout.strip().splitlines()
    except (OSError, subprocess.SubprocessError):
        return ""
    return short_source(out[0]) if out else ""


def load_nm(elf: Path) -> NmTable | None:
    tool = shutil.which(CROSS + "nm") or shutil.which("nm")
    if not tool or not elf.exists():
        return None
    try:
        out = subprocess.run([tool, "-n", str(elf)], capture_output=True, text=True,
                             timeout=60).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    return NmTable.parse(out)


UBOOT_RELOC_RX = re.compile(r"using memory 0x[0-9a-f]+-(0x[0-9a-f]+) for malloc\(\)")
UBOOT_LOAD = 0x6000_0000  # BL33 load address (boot/README.md); u-boot ELF is linked at 0


def uboot_reloc_addr(lines: Iterable[ConsoleLine]) -> int | None:
    """U-Boot's relocation address. U-Boot prints `using memory A-B for malloc()`, and its
    malloc arena ends exactly at gd->relocaddr (board_r.c initr_malloc)."""
    for line in lines:
        if m := UBOOT_RELOC_RX.search(line.text):
            return int(m[1], 16)
    return None


def boot_images(lines: Sequence[ConsoleLine], baremetal_elf: Path | None = None) -> list[Image]:
    """The ELF images of the boot chain, as they are laid out in a run."""
    w = work_dir()
    tfa = w / "build" / "tf-a" / "qemu" / "release"
    cands: list[tuple[str, Path, int, str]] = [
        ("bl1.elf", tfa / "bl1" / "bl1.elf", 0, ""),
        ("bl2.elf", tfa / "bl2" / "bl2.elf", 0, ""),
        ("bl31.elf", tfa / "bl31" / "bl31.elf", 0, ""),
        ("baremetal.elf", baremetal_elf or w / "out" / "baremetal" / "baremetal.elf", 0, ""),
        ("vmlinux", w / "build" / "linux" / "vmlinux", 0, "booted with nokaslr"),
    ]
    uboot = w / "build" / "u-boot" / "u-boot"
    reloc = uboot_reloc_addr(lines)
    if reloc is not None:
        cands.append(("u-boot", uboot, reloc, f"relocated to {reloc:#x}"))
    cands.append(("u-boot", uboot, UBOOT_LOAD, "before relocation"))
    images: list[Image] = []
    tables: dict[Path, NmTable | None] = {}
    for name, elf, off, note in cands:
        if elf not in tables:
            tables[elf] = load_nm(elf)
        table = tables[elf]
        if table is not None:
            images.append(Image(name, elf, table, off, note))
    return images


# ---- device registers ---------------------------------------------------------------------
_XP_RX = re.compile(r"^([0-9a-fA-F]+):((?:\s+0x[0-9a-fA-F]{8})+)", re.M)
REG_BLOCKS = [(0x000, 12)] + [(0x100 + ch * 0x40, 8) for ch in range(4)]


def parse_xp(text: str) -> dict[int, int]:
    """`xp /Nwx addr` output -> {address: 32-bit value}."""
    out: dict[int, int] = {}
    for m in _XP_RX.finditer(text):
        base = int(m[1], 16)
        for i, v in enumerate(m[2].split()):
            out[base + 4 * i] = int(v, 16)
    return out


def decode_registers(values: dict[int, int]) -> list[str]:
    try:
        from tools.regmap.decode import decode_reg
        from tools.regmap.model import load
        spec = load()
    except Exception as e:  # noqa: BLE001  (decoder optional: raw values are still useful)
        return [f"{a:#010x} = {v:#010x}" for a, v in sorted(values.items())] + [
            f"(tools.regmap unavailable: {e})"]
    return [decode_reg(spec, a, v) for a, v in sorted(values.items())]


def decode_trace_tail(trace: Path, out: Path, n: int = 200) -> str:
    """Last n chipsim_dma_* events, annotated by `python -m tools.regmap decode --trace`."""
    if not trace.exists() or trace.stat().st_size == 0:
        return ""
    tail = trace.read_text(errors="replace").splitlines()[-n:]
    raw = out.with_name("trace-tail.raw.txt")
    raw.write_text("\n".join(tail) + "\n")
    try:
        res = subprocess.run([sys.executable, "-m", "tools.regmap", "decode", "--trace",
                              str(raw), "--pattern", TRACE_PATTERN], cwd=REPO,
                             capture_output=True, text=True, timeout=60)
        text = res.stdout if res.returncode == 0 else "\n".join(tail) + "\n" + res.stderr
    except (OSError, subprocess.SubprocessError) as e:
        text = "\n".join(tail) + f"\n(decode failed: {e})\n"
    out.write_text(text)
    return text


def excerpt(text: str, needle: str, after: int = 12) -> str:
    """Lines containing `needle` plus the indented block that follows each (qtree props)."""
    lines = text.splitlines()
    keep: list[str] = []
    for i, line in enumerate(lines):
        if needle in line:
            indent = len(line) - len(line.lstrip())
            keep.append(line)
            for nxt in lines[i + 1:i + 1 + after]:
                if len(nxt) - len(nxt.lstrip()) <= indent:
                    break
                keep.append(nxt)
    return "\n".join(keep)


# ---- the bundle ---------------------------------------------------------------------------
@dataclass
class Triage:
    stage: str
    kind: str        # fail | hang (idle watchdog) | timeout (wall clock) | crash (QEMU died)
    reason: str
    detected_s: float
    run_dir: Path
    diagnosis: str = ""
    last_stage: str = ""
    cpus: list[tuple[CpuState, Location, Location | None]] = field(default_factory=list)
    files: dict[str, str] = field(default_factory=dict)

    @property
    def path(self) -> Path:
        return self.run_dir / "triage.md"


def diagnose(kind: str, cpus: Sequence[tuple[CpuState, Location, Location | None]],
             last_stage: str) -> str:
    """One sentence: what state the guest was found in."""
    verb = {"hang": "hung", "timeout": "still running at the timeout",
            "fail": "stopped after the failure", "crash": "QEMU exited"}.get(kind, kind)
    if not cpus:
        return f"{verb}; no CPU state (QEMU was not running); last boot stage seen: {last_stage}"
    st, loc, _ = cpus[0]
    el = f"EL{st.el}" if st.el is not None else "EL?"
    return f"{verb} at {el} in {loc.describe()} (cpu{st.cpu}); last boot stage seen: {last_stage}"


def collect(run: "QemuRunLike", stage: str, kind: str, reason: str, detected_s: float,
            timeline: Timeline, baremetal_elf: Path | None = None) -> Triage:
    """Inspect the (still running) guest, write the bundle, return it. Never raises."""
    d = run.run_dir
    tri = Triage(stage, kind, reason, detected_s, d)
    tri.last_stage = timeline.label_of(timeline.last.key) if timeline.last else "none"
    tail = run.tail(200)
    (d / "console-tail.txt").write_text("\n".join(format_line(x) for x in tail) + "\n")
    tri.files["console tail"] = "console-tail.txt"
    regs_text = ""
    device: list[str] = []
    if run.alive():
        try:
            q = run.qmp()
            q.execute("stop")
            status = q.execute("query-status")
            (d / "qmp-status.json").write_text(json.dumps(status, indent=2) + "\n")
            tri.files["QMP status"] = "qmp-status.json"
            regs_text = q.hmp("info registers -a")
            (d / "registers.txt").write_text(regs_text)
            tri.files["CPU registers"] = "registers.txt"
            dump = "".join(q.hmp(f"xp /{n}wx {DMA_BASE + off:#x}") for off, n in REG_BLOCKS)
            values = parse_xp(dump)
            device = decode_registers(values) if values else [
                f"register window {DMA_BASE:#x} not accessible through the monitor "
                f"({dump.splitlines()[0].strip() if dump.strip() else 'no output'}): "
                "is the chipsim-dma device in this QEMU?"]
            (d / "device-regs.txt").write_text(dump + "\n" + "\n".join(device) + "\n")
            tri.files["DMA registers"] = "device-regs.txt"
            for cmd, name in (("info qtree", "qtree.txt"), ("info mtree -f", "mtree.txt")):
                ex = excerpt(q.hmp(cmd), "chipsim")
                (d / name).write_text(ex + "\n")
                tri.files[cmd] = name
            q.close()
        except (QMPError, OSError) as e:
            tri.files["QMP error"] = str(e)
    images = boot_images(run.lines, baremetal_elf) if regs_text else []
    for st in parse_info_registers(regs_text):
        pc = symbolize(st.pc, images, real_addr2line)
        lr = symbolize(st.lr, images, real_addr2line) if st.lr is not None else None
        tri.cpus.append((st, pc, lr))
    trace_text = decode_trace_tail(run.trace_path, d / "trace-tail.txt")
    if trace_text:
        tri.files["DMA trace tail (decoded)"] = "trace-tail.txt"
    tri.diagnosis = diagnose(kind, tri.cpus, tri.last_stage)
    tri.path.write_text(render(tri, tail, device, trace_text, timeline))
    return tri


def render(tri: Triage, tail: Sequence[ConsoleLine], device: Sequence[str], trace_text: str,
           timeline: Timeline) -> str:
    md = [f"# Triage: stage `{tri.stage}` {tri.kind.upper()}", "",
          f"**Diagnosis:** {tri.diagnosis}", "",
          f"- Reason: {tri.reason}",
          f"- Detected after {tri.detected_s:.1f} s of guest run time",
          f"- Run directory: `{rel(tri.run_dir)}` (command line in `command.txt`)", ""]
    md += ["## Boot stages seen", "", "| Stage | t (s) |", "|---|---|"]
    md += [f"| {h.label} | {h.t:.2f} |" for h in timeline.hits]
    if timeline.missing:
        md += ["", "Never seen: " + ", ".join(timeline.label_of(k) for k in timeline.missing)]
    md += [""]
    if tri.cpus:
        md += ["## CPUs", "", "| CPU | PSTATE | PC | LR |", "|---|---|---|---|"]
        for st, pc, lr in tri.cpus:
            md.append(f"| {st.cpu} | {st.pstate} | `{pc.describe()}` | "
                      f"`{lr.describe() if lr else '-'}` |")
        md.append("")
    if device:
        md += ["## DMA registers (read through the monitor, decoded)", "", "```", *device,
               "```", ""]
    if trace_text:
        md += ["## Last DMA trace events (decoded)", "", "```",
               *trace_text.splitlines()[-30:], "```", ""]
    md += ["## Console (last 40 lines)", "", "```", *(format_line(x) for x in tail[-40:]),
           "```", "", "## Files", ""]
    md += [f"- {k}: `{v}`" for k, v in tri.files.items()]
    return "\n".join(md) + "\n"


class QemuRunLike(Protocol):
    """What collect() needs from a run; harness.qemu.QemuRun satisfies it."""
    run_dir: Path
    trace_path: Path
    lines: list[ConsoleLine]

    def alive(self) -> bool: ...
    def tail(self, n: int = 200) -> list[ConsoleLine]: ...
    def qmp(self) -> QMP: ...
