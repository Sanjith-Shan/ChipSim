"""The one QEMU launcher every guest run goes through (bare metal, Linux boot, dmatest).

It owns three things no stage should reimplement:
  - a QMP socket on every run, so a failing or hung guest can be inspected before it is killed;
  - two separate clocks: a wall-clock timeout, and a no-output watchdog. A guest that prints
    nothing for `idle_timeout` seconds is a HANG, a different diagnosis from "too slow";
  - optional `chipsim_dma_*` trace events to a file (`--trace`).

Console output is cleaned (ANSI, CR) and written live to console.log as `  12.345 | text`.
"""

from __future__ import annotations

import atexit
import os
import re
import selectors
import shlex
import shutil
import subprocess
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Mapping, Sequence

from harness.common import clean_console, kill_group
from harness.console import ConsoleLine, format_line
from harness.qmp import QMP, QMPError

TRACE_EVENTS = "chipsim_dma_*"
_LIVE: set["QemuRun"] = set()


@atexit.register
def _kill_live_runs() -> None:
    """A harness that exits mid-stage (Ctrl-C, SIGTERM) must not leave guests running."""
    for run in list(_LIVE):
        if run.proc is not None and run.proc.poll() is None:
            kill_group(run.proc)


@dataclass
class Event:
    """Why `expect` returned. kind: match | fail | idle | wall | exit."""
    kind: str
    key: str = ""
    match: re.Match[str] | None = None
    t: float = 0.0
    detail: str = ""


@dataclass(eq=False)
class QemuRun:
    """A guest run. `argv` is a launcher command that forwards trailing QEMU arguments,
    i.e. scripts/run_boot.sh (or a script built on it); the QMP and trace options are appended
    after `--`."""
    argv: Sequence[str]
    run_dir: Path
    wall_timeout: float = 300.0
    idle_timeout: float = 60.0
    trace: bool = False
    env: Mapping[str, str] = field(default_factory=dict)
    extra_qemu_args: Sequence[str] = ()

    proc: subprocess.Popen[bytes] | None = field(init=False, default=None)
    lines: list[ConsoleLine] = field(init=False, default_factory=list)
    t0: float = field(init=False, default=0.0)
    last_output: float = field(init=False, default=0.0)

    def __post_init__(self) -> None:
        self.run_dir.mkdir(parents=True, exist_ok=True)
        # AF_UNIX paths are limited to 108 bytes: keep the socket in a short temp dir.
        self._sockdir = Path(tempfile.mkdtemp(prefix="chipsim-qmp-"))
        self.qmp_path = self._sockdir / "qmp.sock"
        self.trace_path = self.run_dir / "dma-trace.log"
        self.console_path = self.run_dir / "console.log"
        self._partial = ""   # text after the last newline
        self._window = ""    # unconsumed text for expect()
        self._log = self.console_path.open("w")
        self._sel = selectors.DefaultSelector()
        self.exit_code: int | None = None

    # ---- lifecycle -------------------------------------------------------------------------
    def command(self) -> list[str]:
        qemu_args = ["-qmp", f"unix:{self.qmp_path},server=on,wait=off",
                     *self.extra_qemu_args]
        if self.trace:
            # -D as well: depending on the trace backend, `file=` alone can still leave the
            # events on stderr, i.e. in the middle of the serial console.
            qemu_args += ["-trace", f"enable={TRACE_EVENTS},file={self.trace_path}",
                          "-D", str(self.trace_path)]
        # Belt and braces: coreutils timeout outlives a harness that is itself killed.
        guard = (["timeout", "--kill-after=10", str(int(self.wall_timeout + 60))]
                 if shutil.which("timeout") else [])
        return [*guard, "nice", "-n", "10", *self.argv, "--", *qemu_args]

    def start(self) -> None:
        cmd = self.command()
        (self.run_dir / "command.txt").write_text(shlex.join(cmd) + "\n")
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, start_new_session=True,
                                     env={**os.environ, **self.env})
        assert self.proc.stdout is not None
        self._fd = self.proc.stdout.fileno()
        os.set_blocking(self._fd, False)
        self._sel.register(self._fd, selectors.EVENT_READ)
        self.t0 = self.last_output = time.monotonic()
        _LIVE.add(self)

    def now(self) -> float:
        return time.monotonic() - self.t0

    def alive(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def send(self, text: str) -> None:
        assert self.proc is not None and self.proc.stdin is not None
        self.proc.stdin.write(text.encode() + b"\n")
        self.proc.stdin.flush()

    def qmp(self) -> QMP:
        q = QMP(self.qmp_path)
        q.connect(wait=3.0)
        return q

    def stop(self) -> None:
        """End the run: ask QEMU to quit over QMP, then kill the process group."""
        if self.alive() and self.qmp_path.exists():
            try:
                q = self.qmp()
                q.execute("quit")
                q.close()
                assert self.proc is not None
                self.proc.wait(timeout=5)
            except (QMPError, OSError, subprocess.TimeoutExpired):
                pass
        _LIVE.discard(self)
        if self.proc is not None:
            if self.proc.poll() is None:
                kill_group(self.proc)
            self._drain()
            self.exit_code = self.proc.returncode
        self._flush_partial()
        self._log.close()
        try:
            self._sel.close()
            if self.qmp_path.exists():
                self.qmp_path.unlink()
            self._sockdir.rmdir()
        except OSError:
            pass

    # ---- output ----------------------------------------------------------------------------
    def _feed(self, data: bytes) -> None:
        text = data.decode("utf-8", "replace")
        self._window += text
        if len(self._window) > 1 << 20:
            self._window = self._window[-(1 << 19):]
        buf = self._partial + text
        *complete, self._partial = buf.split("\n")
        t = self.now()
        for raw in complete:
            line = ConsoleLine(t, clean_console(raw))
            self.lines.append(line)
            self._log.write(format_line(line) + "\n")
        self._log.flush()

    def _flush_partial(self) -> None:
        if self._partial and not self._log.closed:
            line = ConsoleLine(self.now(), clean_console(self._partial))
            self.lines.append(line)
            self._log.write(format_line(line) + "\n")
            self._partial = ""

    def _read(self) -> bytes | None:
        """Whatever is available now; b"" at EOF, None if nothing yet."""
        try:
            return os.read(self._fd, 65536)
        except BlockingIOError:
            return None
        except (OSError, ValueError, AttributeError):
            return b""

    def _drain(self) -> None:
        if self.proc is None:
            return
        while data := self._read():
            self._feed(data)

    def expect(self, patterns: Mapping[str, str | re.Pattern[str]],
               fail: Mapping[str, str | re.Pattern[str]] | None = None,
               timeout: float | None = None) -> Event:
        """Read console output until one of `patterns` (-> 'match') or `fail` (-> 'fail')
        appears, the guest goes quiet for idle_timeout ('idle'), the wall clock or `timeout`
        runs out ('wall'), or QEMU exits ('exit'). Matched text is consumed."""
        assert self.proc is not None, "start() first"
        pats = {k: re.compile(v) if isinstance(v, str) else v for k, v in patterns.items()}
        fails = {k: re.compile(v) if isinstance(v, str) else v for k, v in (fail or {}).items()}
        wall_deadline = self.t0 + self.wall_timeout
        deadline = min(wall_deadline, time.monotonic() + timeout) if timeout else wall_deadline
        while True:
            clean = clean_console(self._window)
            for kind, table in (("fail", fails), ("match", pats)):
                hits = [(m.start(), k, m) for k, rx in table.items() if (m := rx.search(clean))]
                if hits:
                    _, key, m = min(hits, key=lambda h: h[0])
                    self._window = clean[m.end():]
                    return Event(kind, key, m, self.now())
            now = time.monotonic()
            if self.proc.poll() is not None:
                self._drain()
                if clean_console(self._window) != clean:
                    continue  # last words arrived with the exit: match them first
                self.exit_code = self.proc.returncode
                return Event("exit", t=self.now(), detail=f"QEMU exited with {self.exit_code}")
            if now - self.last_output > self.idle_timeout:
                return Event("idle", t=self.now(),
                             detail=f"no console output for {self.idle_timeout:.0f} s")
            if now > deadline:
                which = "stage wall-clock" if deadline == wall_deadline else "step"
                return Event("wall", t=self.now(),
                             detail=f"{which} timeout after {self.now():.0f} s")
            for _key, _ in self._sel.select(timeout=0.2):
                self._drain_once()

    def _drain_once(self) -> None:
        data = self._read()
        if data == b"":
            self._sel.unregister(self._fd)  # EOF: stop selecting, wait for the exit status
            time.sleep(0.1)
            return
        if data:
            self.last_output = time.monotonic()
            self._feed(data)

    def tail(self, n: int = 200) -> list[ConsoleLine]:
        return self.lines[-n:]
