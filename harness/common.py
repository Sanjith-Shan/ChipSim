"""Paths, environment facts and a logged subprocess runner shared by every harness module."""

from __future__ import annotations

import datetime as dt
import os
import platform
import re
import selectors
import shlex
import signal
import socket
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping, Sequence

REPO = Path(__file__).resolve().parents[1]
NICE = ["nice", "-n", "10"]  # the build host is shared with other jobs


def work_dir() -> Path:
    """$CHIPSIM_WORK (default ~/chipsim/work): third-party sources, build trees, artifacts."""
    return Path(os.environ.get("CHIPSIM_WORK", str(Path.home() / "chipsim" / "work")))


def out_dir() -> Path:
    return work_dir() / "out"


def results_root() -> Path:
    return Path(os.environ.get("CHIPSIM_RESULTS", str(REPO / "results")))


def utc_stamp(now: dt.datetime | None = None) -> str:
    """Directory-friendly UTC timestamp, sortable: 20261204T105812Z."""
    now = now or dt.datetime.now(dt.timezone.utc)
    return now.strftime("%Y%m%dT%H%M%SZ")


def new_run_dir(suite: str) -> Path:
    """results/<suite>/<UTC timestamp>/, made unique if two runs start in the same second."""
    base = results_root() / suite / utc_stamp()
    path, n = base, 1
    while path.exists():
        n += 1
        path = base.with_name(f"{base.name}-{n}")
    path.mkdir(parents=True)
    return path


def parse_versions(text: str) -> dict[str, str]:
    """scripts/versions.env: plain KEY=value lines, '#' comments."""
    out: dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        out[key.strip()] = value.strip()
    return out


def versions() -> dict[str, str]:
    path = REPO / "scripts" / "versions.env"
    return parse_versions(path.read_text()) if path.exists() else {}


def git_info() -> dict[str, Any]:
    """Commit of the checkout. The remote build host runs on a snapshot without .git, so fall
    back to $CHIPSIM_GIT_COMMIT / $GITHUB_SHA and say where the value came from."""
    try:
        commit = subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"], text=True,
                                capture_output=True, timeout=10, check=True).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain"], text=True,
                               capture_output=True, timeout=30).stdout.strip() != ""
        return {"commit": commit, "dirty": dirty, "source": "git"}
    except (OSError, subprocess.SubprocessError):
        pass
    for var in ("CHIPSIM_GIT_COMMIT", "GITHUB_SHA"):
        if os.environ.get(var):
            return {"commit": os.environ[var], "dirty": None, "source": var}
    return {"commit": None, "dirty": None, "source": "unavailable (no .git in this tree)"}


def host_info() -> dict[str, Any]:
    mem_gib: float | None = None
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemTotal:"):
                mem_gib = round(int(line.split()[1]) / 2**20, 1)
    except OSError:
        pass
    try:
        load = [round(x, 2) for x in os.getloadavg()]
    except OSError:
        load = []
    return {"hostname": socket.gethostname(), "system": platform.system(),
            "release": platform.release(), "machine": platform.machine(),
            "cpus": os.cpu_count(), "mem_gib": mem_gib, "loadavg": load,
            "python": platform.python_version(), "ci": bool(os.environ.get("CI"))}


@dataclass
class CmdResult:
    argv: list[str]
    rc: int
    duration_s: float
    timed_out: bool
    log: Path
    output: str

    @property
    def ok(self) -> bool:
        return self.rc == 0 and not self.timed_out

    def tail(self, n: int = 20) -> str:
        return "\n".join(self.output.splitlines()[-n:])


def run_logged(argv: Sequence[str], log: Path, timeout: float, *, cwd: Path = REPO,
               env: Mapping[str, str] | None = None, nice: bool = True,
               echo: bool = False) -> CmdResult:
    """Run a command to completion with a wall-clock timeout, output (stdout+stderr) to `log`.

    The child gets its own process group so a timeout kills everything it started."""
    full = (NICE if nice else []) + list(argv)
    log.parent.mkdir(parents=True, exist_ok=True)
    merged = {**os.environ, **(env or {})}
    t0 = time.monotonic()
    timed_out = False
    with log.open("w") as fh:
        fh.write(f"$ {shlex.join(full)}\n")
        fh.flush()
        proc = subprocess.Popen(full, cwd=cwd, env=merged, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                start_new_session=True)
        assert proc.stdout is not None
        fd = proc.stdout.fileno()
        chunks: list[str] = []
        deadline = t0 + timeout
        try:
            with selectors.DefaultSelector() as sel:
                sel.register(fd, selectors.EVENT_READ)
                while True:
                    if sel.select(timeout=0.5):
                        data = os.read(fd, 65536)
                        if not data:
                            break  # EOF: the child (and everything it started) closed stdout
                        text = data.decode("utf-8", "replace")
                        chunks.append(text)
                        fh.write(text)
                        fh.flush()
                        if echo:
                            sys.stdout.write(text)
                            sys.stdout.flush()
                    if time.monotonic() > deadline:
                        timed_out = True
                        kill_group(proc)
                        fh.write(f"\n[harness] killed after {timeout:.0f} s wall-clock timeout\n")
                        break
        except BaseException:
            kill_group(proc)  # harness interrupted (Ctrl-C, SIGTERM): take the child with us
            raise
        try:
            rc = proc.wait(timeout=max(1.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            timed_out = True
            kill_group(proc)
            rc = proc.wait()
        proc.stdout.close()
    return CmdResult(list(full), rc, round(time.monotonic() - t0, 3), timed_out, log,
                     "".join(chunks))


def kill_group(proc: subprocess.Popen[Any], grace: float = 3.0) -> None:
    """SIGTERM the process group, then SIGKILL whatever is left after `grace` seconds."""
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(proc.pid, sig)
        except (ProcessLookupError, PermissionError):
            return
        try:
            proc.wait(timeout=grace)
            return
        except subprocess.TimeoutExpired:
            continue


_ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


def clean_console(text: str) -> str:
    """Strip ANSI escapes and carriage returns (U-Boot redraws lines with them)."""
    text = _ANSI.sub("", text)
    # A bare '\r' inside a line means "overwrite from column 0": keep the last segment.
    return "\n".join(part.rstrip("\r").rsplit("\r", 1)[-1] for part in text.split("\n"))


def rel(path: Path | str) -> str:
    """Repo-relative path for reports when possible."""
    p = Path(path).resolve()
    try:
        return str(p.relative_to(REPO))
    except ValueError:
        return str(p)
