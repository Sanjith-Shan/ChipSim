#!/usr/bin/env python3
"""Run one ChipSim test vector (.vec) on the QEMU model.

Implements the runner interface of docs/CONTRACT.md:

    run_vec.py --vec in.vec --out out.jsonl [--param name=value ...]

QEMU is started with the qtest accelerator, so this script owns simulated
time: QEMU_CLOCK_VIRTUAL only moves when we tell it to. Register and memory
ops go over the qtest protocol and take zero time. The four DMA interrupt
lines are intercepted at the device outputs (qtest irq_intercept_out), which
gives one clean message per edge.

Time is moved in exact steps. Before each step the runner asks the device
(QOM property next-event-ns, over QMP) when its timer fires next; interrupt
lines can only change at those instants or on a register write. Stepping to
min(next event, target) therefore stamps every edge with its exact time and
lets WAIT stop exactly on the edge it waits for.

Parameters (P lines in the vector, then --param overrides): lat_rd, lat_wr.
They become the device properties lat-rd / lat-wr.

Stdlib only (Python 3.12).
"""

import argparse
import base64
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

DMA_BASE = 0x0B000000
RAM_BASE = 0x40000000
RAM_SIZE = 128 << 20
# What virt preloads into RAM with no -kernel: only its device tree, at the
# RAM base. The DTB buffer is at most 1 MiB (QEMU's FDT_MAX_SIZE); clearing
# 2 MiB covers it with margin. `--check-ram` proves the rest is zero.
PRELOAD_SIZE = 2 << 20
DEV_PATH = "/machine/chipsim-dma0"
NUM_CH = 4
PARAMS = {"lat_rd": 2, "lat_wr": 2}
B64_CHUNK = 1 << 16


class VecError(Exception):
    """Malformed vector or protocol failure: the runner exits non-zero."""


def default_qemu():
    work = os.environ.get("CHIPSIM_WORK", os.path.expanduser("~/chipsim/work"))
    return os.path.join(work, "out/qemu/bin/qemu-system-aarch64")


# --------------------------------------------------------------------------
# Vector parsing (docs/CONTRACT.md "Compiled .vec file")

def parse_vec(path):
    """Return (params, ops); each op is a tuple (name, args...)."""
    params, ops = {}, []
    arity = {"P": 2, "W": 2, "R": 1, "MW": 2, "MF": 3, "MR": 2, "ADV": 1,
             "WAIT": 2, "END": 0}
    with open(path, encoding="ascii") as f:
        for lineno, raw in enumerate(f, 1):
            words = raw.split("#", 1)[0].split()
            if not words:
                continue
            op, args = words[0], words[1:]
            if op not in arity or len(args) != arity[op]:
                raise VecError(f"{path}:{lineno}: bad op: {raw.strip()}")
            if op == "P":
                # P lines are ops too: they count for the op index `i`
                if any(o[0] != "P" for o in ops):
                    raise VecError(f"{path}:{lineno}: P after other ops")
                if args[0] not in PARAMS:
                    raise VecError(f"{path}:{lineno}: unknown param {args[0]}")
                params[args[0]] = int(args[1], 0)
                ops.append((op,))
            elif op == "MW":
                ops.append((op, int(args[0], 16), bytes.fromhex(args[1])))
            elif op == "ADV":
                ops.append((op, int(args[0], 10)))
            elif op == "WAIT":
                ops.append((op, int(args[0], 16), int(args[1], 10)))
            else:
                ops.append((op, *(int(a, 16) for a in args)))
    return params, ops


def xorshift_bytes(seed, n):
    """MF fill stream: xorshift32, one byte (low 8 bits) per step."""
    state = seed or 1
    out = bytearray(n)
    for i in range(n):
        state ^= (state << 13) & 0xFFFFFFFF
        state ^= state >> 17
        state ^= (state << 5) & 0xFFFFFFFF
        out[i] = state & 0xFF
    return bytes(out)


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


# --------------------------------------------------------------------------
# QEMU connection

class Qemu:
    """A QEMU child with a qtest channel and a QMP channel."""

    def __init__(self, binary, lat_rd, lat_wr):
        self.tmp = tempfile.TemporaryDirectory(prefix="chipsim-vec-")
        qtest_path = os.path.join(self.tmp.name, "qtest.sock")
        qmp_path = os.path.join(self.tmp.name, "qmp.sock")
        listeners = []
        for path in (qtest_path, qmp_path):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.bind(path)
            s.listen(1)
            s.settimeout(30)
            listeners.append(s)

        self.proc = subprocess.Popen([
            binary,
            "-machine", "virt,gic-version=3", "-m", "128M",
            "-accel", "qtest", "-display", "none",
            "-qtest", f"unix:{qtest_path}", "-qtest-log", "/dev/null",
            "-chardev", f"socket,path={qmp_path},id=qmp",
            "-object", "monitor-qmp,id=qmp0,chardev=qmp",
            "-global", f"chipsim-dma.lat-rd={lat_rd}",
            "-global", f"chipsim-dma.lat-wr={lat_wr}",
        ], stdin=subprocess.DEVNULL)

        self.qtest = listeners[0].accept()[0].makefile("rw", newline="\n")
        self.qmp = listeners[1].accept()[0].makefile("rw", newline="\n")
        for s in listeners:
            s.close()
        self.pending_irqs = []   # (channel, level) seen since the last drain
        self.qmp_read()          # greeting
        self.qmp_cmd("qmp_capabilities")

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.tmp.cleanup()

    # qtest: one command line, one OK/FAIL line back. "IRQ raise|lower n"
    # lines arrive in between, in the order the edges happened.
    def cmd(self, line):
        self.qtest.write(line + "\n")
        self.qtest.flush()
        while True:
            rsp = self.qtest.readline()
            if not rsp:
                raise VecError(f"QEMU closed the qtest channel after: {line}")
            words = rsp.split()
            if words[0] == "IRQ":
                self.pending_irqs.append((int(words[2]), int(words[1] == "raise")))
                continue
            if words[0] != "OK":
                raise VecError(f"qtest: {line!r} -> {rsp.strip()!r}")
            return words[1:]

    def qmp_read(self):
        while True:
            line = self.qmp.readline()
            if not line:
                raise VecError("QEMU closed the QMP channel")
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def qmp_cmd(self, name, **args):
        self.qmp.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.qmp.flush()
        rsp = self.qmp_read()
        if "error" in rsp:
            raise VecError(f"QMP {name}: {rsp['error']}")
        return rsp.get("return")

    def next_event(self):
        return self.qmp_cmd("qom-get", path=DEV_PATH, property="next-event-ns")


# --------------------------------------------------------------------------
# Runner

class Runner:
    def __init__(self, qemu, out):
        self.q = qemu
        self.out = out
        self.now = 0                 # vector time, ns
        self.lines = [0] * NUM_CH

    def emit(self, **rec):
        self.out.write(json.dumps(rec, separators=(",", ":")) + "\n")

    def emit_drain(self):
        """Report irq edges collected by the last command, stamped now."""
        for ch, level in self.q.pending_irqs:
            self.lines[ch] = level
            self.emit(k="irq", ch=ch, level=level, t=self.now)
        self.q.pending_irqs.clear()

    def line_mask(self):
        return sum(level << ch for ch, level in enumerate(self.lines))

    def step_to(self, t):
        if t > self.now:
            got = int(self.q.cmd(f"clock_step {t - self.now}")[0])
            if got != t:
                raise VecError(f"clock_step to {t} landed at {got}")
            self.now = t
        self.emit_drain()

    def advance(self, until, stop_mask=0):
        """Move time to `until`, visiting every device event on the way.
        With stop_mask, stop at the first instant a line in it is high.
        Returns True if stopped early."""
        while True:
            if self.line_mask() & stop_mask:
                return True
            if self.now >= until:
                return False
            nxt = self.q.next_event()
            if nxt != -1 and nxt <= self.now:
                raise VecError(f"device event at {nxt} is not after {self.now}")
            self.step_to(until if nxt == -1 else min(nxt, until))

    def run(self, ops):
        q = self.q
        for i, op in enumerate(ops):
            name = op[0]
            if name == "P":
                pass  # applied on the QEMU command line
            elif name == "W":
                q.cmd(f"writel {DMA_BASE + op[1]:#x} {op[2]:#x}")
                self.emit_drain()
            elif name == "R":
                val = int(q.cmd(f"readl {DMA_BASE + op[1]:#x}")[0], 0)
                self.emit_drain()
                self.emit(k="R", i=i, off=f"{op[1]:#x}", val=f"0x{val:08x}",
                          t=self.now)
            elif name == "MW":
                self.mem_write(op[1], op[2])
            elif name == "MF":
                self.mem_write(op[1], xorshift_bytes(op[3], op[2]))
            elif name == "MR":
                data = self.mem_read(op[1], op[2])
                rec = {"k": "MR", "i": i, "addr": f"{op[1]:#x}", "len": op[2],
                       "hash": f"0x{fnv1a64(data):016x}"}
                if op[2] <= 64:
                    rec["hex"] = data.hex()
                self.emit(**rec)
            elif name == "ADV":
                self.advance(self.now + op[1])
            elif name == "WAIT":
                hit = self.advance(self.now + op[2], stop_mask=op[1])
                self.emit(k="WAIT", i=i, t=self.now,
                          lines=f"{self.line_mask() & op[1]:#x}",
                          timeout=not hit)
            elif name == "END":
                return i + 1
        raise VecError("vector has no END")

    def check_ram_zero(self):
        zero = bytes(B64_CHUNK)
        for off in range(0, RAM_SIZE, B64_CHUNK):
            if self.mem_read(RAM_BASE + off, B64_CHUNK) != zero:
                raise VecError(f"RAM not zero at {RAM_BASE + off:#x} after clearing")

    def mem_write(self, addr, data):
        for off in range(0, len(data), B64_CHUNK):
            part = data[off:off + B64_CHUNK]
            b64 = base64.b64encode(part).decode()
            self.q.cmd(f"b64write {addr + off:#x} {len(part):#x} {b64}")

    def mem_read(self, addr, length):
        data = bytearray()
        for off in range(0, length, B64_CHUNK):
            n = min(B64_CHUNK, length - off)
            data += base64.b64decode(self.q.cmd(f"b64read {addr + off:#x} {n:#x}")[0])
        return bytes(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--vec", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--param", action="append", default=[], metavar="NAME=VALUE")
    ap.add_argument("--check-ram", action="store_true",
                    help="self-test: verify all of RAM reads as zero before the first op")
    ap.add_argument("--qemu", default=default_qemu(),
                    help="qemu-system-aarch64 (default: $CHIPSIM_WORK/out/qemu/bin)")
    args = ap.parse_args()

    try:
        vparams, ops = parse_vec(args.vec)
        params = dict(PARAMS, **vparams)
        for p in args.param:
            name, _, value = p.partition("=")
            if name not in PARAMS:
                raise VecError(f"unknown param {name}")
            params[name] = int(value, 0)

        wall0 = time.monotonic()
        qemu = Qemu(args.qemu, params["lat_rd"], params["lat_wr"])
        try:
            with open(args.out, "w", encoding="ascii") as out:
                r = Runner(qemu, out)
                r.emit(k="hdr", model="qemu", spec="1.0", params=params)
                qemu.cmd(f"irq_intercept_out {DEV_PATH} sysbus-irq")
                # CONTRACT: vector RAM reads as zero at the start. Without a
                # kernel, virt still writes its device tree at the RAM base.
                qemu.cmd(f"memset {RAM_BASE:#x} {PRELOAD_SIZE:#x} 0")
                if args.check_ram:
                    r.check_ram_zero()
                count = r.run(ops)
                r.emit(k="end", t=r.now, wall_s=round(time.monotonic() - wall0, 3),
                       ops=count)
        finally:
            qemu.close()
    except (VecError, OSError, ValueError) as e:
        print(f"run_vec.py: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
