#!/usr/bin/env python3
"""Run a command (usually scripts/run_boot.sh) and prefix every console line with host time.

    boot/tools/stamp_log.py [--out FILE] [--timeout S] [--expect REGEX [--send TEXT]]... -- CMD...

Each output line is written as "[ 12345.678] text", where the number is milliseconds of the host
MONOTONIC clock (time.monotonic) since this tool started the command, taken when the first byte
of that line arrived on the pipe. That is host wall time as seen through QEMU's serial pipe, not
guest time (the kernel's own "[    0.123456]" printk stamps are guest time: the generic timer).

--expect/--send pairs drive the console like a person would: wait until REGEX appears in the
output (anywhere in the stream, not only at line starts), then type TEXT (a trailing newline is
added). After the last --expect matches, the command is stopped (SIGTERM, then SIGKILL) and the
tool exits 0. If --timeout seconds pass first it exits 1; if the command exits first, 2.
With no --expect, it just runs the command to completion (or timeout) and stamps its output.
"""
import argparse
import os
import re
import select
import signal
import subprocess
import sys
import time


def parse():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", help="also write the stamped log here")
    ap.add_argument("--timeout", type=float, default=300.0)
    ap.add_argument("--expect", action="append", default=[], dest="steps",
                    type=lambda s: ("expect", s))
    ap.add_argument("--send", action="append", default=[], dest="steps",
                    type=lambda s: ("send", s))
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    if a.cmd and a.cmd[0] == "--":
        a.cmd = a.cmd[1:]
    if not a.cmd:
        ap.error("missing command after --")
    return a


def main():
    a = parse()
    steps = list(a.steps)  # in command-line order, argparse keeps order in the shared list
    out = open(a.out, "w") if a.out else None
    t0 = time.monotonic()
    p = subprocess.Popen(a.cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, start_new_session=True)
    fd = p.stdout.fileno()
    line, line_t = b"", None
    window = ""          # unconsumed text for --expect matching
    rc = None

    def emit(raw, t):
        text = raw.decode("utf-8", "replace").rstrip("\r\n").replace("\r", "")
        s = "[%10.3f] %s\n" % ((t - t0) * 1000.0, text)
        sys.stdout.write(s)
        sys.stdout.flush()
        if out:
            out.write(s)
            out.flush()

    def advance():
        """Consume leading --send steps; return the current expect regex or None if done."""
        nonlocal window
        while steps and steps[0][0] == "send":
            p.stdin.write(steps.pop(0)[1].encode() + b"\n")
            p.stdin.flush()
        return steps[0][1] if steps else None

    want = advance()
    had_steps = want is not None
    deadline = t0 + a.timeout
    while True:
        now = time.monotonic()
        if now >= deadline:
            rc = 1
            break
        r, _, _ = select.select([fd], [], [], min(0.2, deadline - now))
        if not r:
            if p.poll() is not None:
                rc = 2 if had_steps else p.returncode
                break
            continue
        chunk = os.read(fd, 65536)
        now = time.monotonic()
        if not chunk:
            p.wait()
            rc = 2 if (had_steps and steps) else (0 if had_steps else p.returncode)
            break
        # split into lines, keep the partial tail for the next chunk
        data = line + chunk
        if line_t is None:
            line_t = now
        parts = data.split(b"\n")
        for full in parts[:-1]:
            emit(full, line_t)
            line_t = now
        line = parts[-1]
        if not line:
            line_t = None
        if want is not None:
            window += chunk.decode("utf-8", "replace")
            while want is not None:
                m = re.search(want, window)
                if not m:
                    window = window[-4096:]
                    break
                window = window[m.end():]
                steps.pop(0)
                want = advance()
            if want is None and had_steps:
                rc = 0
                break
    if line:
        emit(line, line_t or time.monotonic())
    if p.poll() is None:
        try:
            os.killpg(p.pid, signal.SIGTERM)
            p.wait(timeout=5)
        except Exception:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
    msg = {0: "done", 1: "TIMEOUT after %.0fs" % a.timeout, 2: "command exited early"}
    note = "[%10.3f] ## stamp_log: %s (rc=%s)\n" % ((time.monotonic() - t0) * 1000.0,
                                                     msg.get(rc, "command exit"), rc)
    sys.stderr.write(note)
    if out:
        out.write(note)
        out.close()
    return rc if rc in (0, 1, 2) else (rc or 0)


if __name__ == "__main__":
    sys.exit(main())
