"""`harness build`: run scripts/build_*.sh in dependency order, only when their inputs changed.

Staleness is a content hash, not a timestamp: every file under a component's input paths
(path + bytes), the versions.env lines with its prefixes, the build command, and the hashes of
the components it depends on (so a new U-Boot rebuilds TF-A, whose FIP contains it). A
component is rebuilt when that hash differs from its stamp in $CHIPSIM_WORK/stamps/<name>.json
or when one of its outputs is missing. The scripts are idempotent themselves; the stamps just
avoid even starting them (a no-op Linux or Buildroot run still costs a minute).
"""

from __future__ import annotations

import datetime as dt
import hashlib
import json
import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Sequence

from harness.common import REPO, rel, run_logged, versions, work_dir

SKIP_DIRS = {"__pycache__", ".pytest_cache", ".mypy_cache", ".ruff_cache"}


@dataclass(frozen=True)
class Component:
    name: str
    command: tuple[str, ...]          # relative to the repo root
    inputs: tuple[str, ...]           # files or directories, repo-relative
    version_prefixes: tuple[str, ...] = ()
    deps: tuple[str, ...] = ()
    outputs: tuple[str, ...] = ()     # relative to $CHIPSIM_WORK
    timeout_s: float = 7200


def _c(name: str, command: Sequence[str], inputs: Sequence[str], prefixes: Sequence[str] = (),
       deps: Sequence[str] = (), outputs: Sequence[str] = (), timeout_s: float = 7200) -> Component:
    return Component(name, tuple(command), tuple(inputs), tuple(prefixes), tuple(deps),
                     tuple(outputs), timeout_s)


BOOT_LIB = "boot/lib.sh"
COMPONENTS: dict[str, Component] = {c.name: c for c in [
    _c("qemu", ["scripts/build_qemu.sh", "-j", "3"],
       ["scripts/build_qemu.sh", "qemu/hw", "qemu/include", "qemu/tests/qtest", "qemu/patches",
        "include/chipsim_dma_regs.h"], ["QEMU_"],
       outputs=["out/qemu/bin/qemu-system-aarch64", "out/qemu/tests/chipsim-dma-test"]),
    _c("systemc", ["scripts/build_systemc.sh", "-j", "3"],
       ["scripts/build_systemc.sh", "systemc", "include"], ["SYSTEMC_"],
       outputs=["out/systemc/chipsim_sc_vec"]),
    _c("rtl", ["scripts/build_rtl.sh"], ["scripts/build_rtl.sh", "rtl", "include"],
       outputs=["out/rtl/chipsim_rtl_vec"]),
    _c("baremetal", ["scripts/build_baremetal.sh"],
       ["scripts/build_baremetal.sh", "baremetal", "include"],
       outputs=["out/baremetal/baremetal.elf", "out/baremetal/chipsim_bm.bin"]),
    _c("uboot", ["scripts/build_uboot.sh"],
       ["scripts/build_uboot.sh", BOOT_LIB, "boot/uboot"], ["UBOOT_"],
       outputs=["out/u-boot.bin", "out/boot-linux.scr", "out/boot-baremetal.scr"]),
    _c("tfa", ["scripts/build_tfa.sh"], ["scripts/build_tfa.sh", BOOT_LIB], ["TFA_"],
       deps=["uboot"], outputs=["out/flash.bin"]),
    _c("linux", ["scripts/build_linux.sh", "normal"],
       ["scripts/build_linux.sh", BOOT_LIB, "boot/linux"], ["LINUX_"],
       outputs=["out/Image"], timeout_s=4 * 3600),
    _c("rootfs", ["scripts/build_rootfs.sh"],
       ["scripts/build_rootfs.sh", "scripts/repack_rootfs.sh", BOOT_LIB, "boot/buildroot",
        "boot/rootfs-overlay"], ["BUILDROOT_"], deps=["linux"],
       outputs=["out/rootfs.cpio.gz"], timeout_s=4 * 3600),
    _c("driver", ["scripts/build_driver.sh"], ["scripts/build_driver.sh", "driver"],
       deps=["linux"]),
]}


def hash_inputs(repo: Path, inputs: Iterable[str], version_lines: Iterable[str],
                command: Sequence[str], dep_hashes: Iterable[str]) -> str:
    """Deterministic over: each input file's repo-relative path and content, in sorted order
    (a missing input hashes as missing), the pinned version lines, the command, dep hashes."""
    h = hashlib.sha256()
    for item in sorted(inputs):
        p = repo / item
        files = sorted(f for f in p.rglob("*") if f.is_file()
                       and not SKIP_DIRS.intersection(f.relative_to(repo).parts)) \
            if p.is_dir() else ([p] if p.is_file() else [])
        if not files:
            h.update(f"missing:{item}\0".encode())
        for f in files:
            h.update(str(f.relative_to(repo)).encode() + b"\0")
            h.update(hashlib.sha256(f.read_bytes()).digest())
    for line in sorted(version_lines):
        h.update(b"v:" + line.encode() + b"\0")
    h.update(b"cmd:" + "\0".join(command).encode() + b"\0")
    for d in dep_hashes:
        h.update(b"dep:" + d.encode() + b"\0")
    return h.hexdigest()


def version_lines(comp: Component, pins: dict[str, str]) -> list[str]:
    return [f"{k}={v}" for k, v in sorted(pins.items())
            if any(k.startswith(p) for p in comp.version_prefixes)]


def order(names: Sequence[str], comps: dict[str, Component] = COMPONENTS,
          with_deps: bool = True) -> list[str]:
    """Topological order of the requested components (plus their deps, when with_deps)."""
    out: list[str] = []
    visiting: set[str] = set()

    def visit(n: str) -> None:
        if n not in comps:
            raise ValueError(f"unknown component {n!r}; components: {', '.join(comps)}")
        if n in out:
            return
        if n in visiting:
            raise ValueError(f"dependency cycle at {n}")
        visiting.add(n)
        for d in comps[n].deps:
            if with_deps:
                visit(d)
        visiting.discard(n)
        out.append(n)

    for n in names:
        visit(n)
    return out if with_deps else [n for n in out if n in names]


@dataclass
class Stamp:
    hash: str
    built_utc: str
    duration_s: float


def stamp_path(name: str) -> Path:
    return work_dir() / "stamps" / f"{name}.json"


def read_stamp(name: str) -> Stamp | None:
    try:
        return Stamp(**json.loads(stamp_path(name).read_text()))
    except (OSError, ValueError, TypeError):
        return None


def write_stamp(name: str, stamp: Stamp) -> None:
    p = stamp_path(name)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(stamp.__dict__, indent=2) + "\n")


@dataclass
class BuildResult:
    name: str
    status: str            # built | up-to-date | failed | unavailable
    duration_s: float = 0.0
    reason: str = ""
    log: str = ""
    hash: str = ""
    extra: dict[str, str] = field(default_factory=dict)


def plan(names: Sequence[str]) -> list[tuple[Component, str, bool, str]]:
    """(component, hash, stale?, why) for each component in build order."""
    pins = versions()
    hashes: dict[str, str] = {}
    rows = []
    for n in order(names):
        c = COMPONENTS[n]
        h = hash_inputs(REPO, c.inputs, version_lines(c, pins), c.command,
                        [hashes[d] for d in c.deps])
        hashes[n] = h
        st = read_stamp(n)
        missing = [o for o in c.outputs if not (work_dir() / o).exists()]
        if st is None:
            why = "no stamp"
        elif st.hash != h:
            why = "inputs changed"
        elif missing:
            why = f"output missing: {missing[0]}"
        else:
            why = ""
        rows.append((c, h, bool(why), why))
    return rows


def build(names: Sequence[str], log_dir: Path, force: bool = False,
          keep_going: bool = False) -> list[BuildResult]:
    results: list[BuildResult] = []
    failed: set[str] = set()
    for c, h, stale, why in plan(names):
        if any(d in failed for d in c.deps):
            results.append(BuildResult(c.name, "failed", reason="dependency failed"))
            failed.add(c.name)
            continue
        if not (REPO / c.command[0]).exists():
            results.append(BuildResult(c.name, "unavailable",
                                       reason=f"{c.command[0]} not present yet"))
            failed.add(c.name)
            continue
        if not stale and not force:
            results.append(BuildResult(c.name, "up-to-date", hash=h))
            continue
        print(f"[build] {c.name}: {why or 'forced'} -> {' '.join(c.command)}", flush=True)
        r = run_logged(list(c.command), log_dir / f"{c.name}.log", c.timeout_s,
                       env={"CHIPSIM_WORK": str(work_dir()), "JOBS": os.environ.get("JOBS", "3")})
        res = BuildResult(c.name, "built" if r.ok else "failed", r.duration_s, log=rel(r.log),
                          hash=h)
        if r.ok:
            write_stamp(c.name, Stamp(h, dt.datetime.now(dt.timezone.utc).strftime(
                "%Y-%m-%dT%H:%M:%SZ"), r.duration_s))
        else:
            res.reason = ("timed out" if r.timed_out else f"exit {r.rc}") + ": " + \
                r.tail(1).strip()[:160]
            failed.add(c.name)
        results.append(res)
        print(f"[build] {c.name}: {res.status} in {r.duration_s:.0f} s", flush=True)
        if failed and not keep_going:
            break
    return results
