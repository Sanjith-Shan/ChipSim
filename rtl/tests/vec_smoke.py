#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Smoke test for chipsim_rtl_vec: run the vectors in rtl/tests/vec and check the JSON-lines
output against hand-derived expectations (format of docs/CONTRACT.md, values and times of
docs/REGISTERS.md section 5.1, and the CONTRACT time model: register ops issued while every
channel is idle are free, so the START write is accepted at vector time "now").

usage: vec_smoke.py <chipsim_rtl_vec> <vec dir>
"""
import json
import os
import subprocess
import sys
import tempfile


def xorshift_bytes(seed, n):
    st = seed or 1
    out = bytearray()
    for _ in range(n):
        st ^= (st << 13) & 0xFFFFFFFF
        st ^= st >> 17
        st ^= (st << 5) & 0xFFFFFFFF
        out.append(st & 0xFF)
    return bytes(out)


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def run(runner, vec, *params):
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "out.jsonl")
        cmd = [runner, "--vec", vec, "--out", out]
        for p in params:
            cmd += ["--param", p]
        subprocess.run(cmd, check=True)
        with open(out) as f:
            return [json.loads(line) for line in f]


class Checker:
    def __init__(self):
        self.n = 0
        self.failed = 0

    def eq(self, what, got, want):
        self.n += 1
        if got != want:
            self.failed += 1
            print(f"  FAIL {what}: got {got!r}, want {want!r}")


def by_index(recs, kind):
    return {r["i"]: r for r in recs if r["k"] == kind}


def check_basic(c, runner, vdir, lat_rd, params):
    recs = run(runner, os.path.join(vdir, "basic.vec"), *params)
    c.eq("hdr", recs[0], {"k": "hdr", "model": "rtl", "spec": "1.0",
                          "params": {"lat_rd": lat_rd, "lat_wr": 2}})
    # The setup writes are free (engine idle): START is accepted at t=0. 256 B, 16-beat chunks.
    t_desc = (lat_rd + 4) + 2 + 2 * (lat_rd + 2 + 2 * 16)
    t_irq = t_desc * 10
    irqs = [r for r in recs if r["k"] == "irq"]
    c.eq("irq edges", irqs, [{"k": "irq", "ch": 0, "level": 1, "t": t_irq},
                             {"k": "irq", "ch": 0, "level": 0, "t": t_irq}])
    w = by_index(recs, "WAIT")[8]
    c.eq("WAIT", (w["t"], w["lines"], w["timeout"]), (t_irq, "0x1", False))
    r = by_index(recs, "R")
    c.eq("STATUS", r[9]["val"], "0x00000002")
    c.eq("STATUS t", r[9]["t"], t_irq)
    c.eq("BYTES_DONE", r[10]["val"], "0x00000100")
    c.eq("DESC_COUNT", r[11]["val"], "0x00000001")
    c.eq("IRQ_STATUS", r[12]["val"], "0x00000001")
    c.eq("IRQ_STATUS after W1C", r[16]["val"], "0x00000000")
    c.eq("R off format", r[9]["off"], "0x104")
    src = xorshift_bytes(0x1234, 256)
    m = by_index(recs, "MR")
    c.eq("MR hash", m[13]["hash"], "0x%016x" % fnv1a64(src))
    c.eq("MR no hex >64", "hex" in m[13], False)
    c.eq("MR hex", m[14]["hex"], src[:16].hex())
    c.eq("MR addr/len", (m[14]["addr"], m[14]["len"]), ("0x40002000", 16))
    c.eq("end", (recs[-1]["k"], recs[-1]["t"], recs[-1]["ops"]), ("end", t_irq, 18))
    times = [x["t"] for x in recs if "t" in x and x["k"] != "end"]
    c.eq("time order", times, sorted(times))


def check_error_and_time(c, runner, vdir):
    recs = run(runner, os.path.join(vdir, "error_and_time.vec"))
    c.eq("hdr params", recs[0]["params"], {"lat_rd": 3, "lat_wr": 1})
    irqs = [(r["ch"], r["level"], r["t"]) for r in recs if r["k"] == "irq"]
    # DESC_ALIGN at the START instant (t=0); the W1C after ADV 1000 lands at t=1000.
    c.eq("irq edges", irqs, [(1, 1, 0), (1, 0, 1000)])
    waits = by_index(recs, "WAIT")
    c.eq("WAIT 1", (waits[5]["t"], waits[5]["lines"], waits[5]["timeout"]), (0, "0x2", False))
    c.eq("WAIT 2 (timeout)", (waits[11]["t"], waits[11]["lines"], waits[11]["timeout"]),
         (1500, "0x0", True))
    r = by_index(recs, "R")
    c.eq("STATUS DESC_ALIGN", r[6]["val"], "0x00000404")
    c.eq("R after ADV is on vector time", (r[8]["t"], r[8]["val"]), (1000, "0x00020000"))
    c.eq("R after W1C", r[10]["val"], "0x00000000")
    c.eq("end", (recs[-1]["t"], recs[-1]["ops"]), (1500, 13))


def check_leftover(c, runner, vdir):
    recs = run(runner, os.path.join(vdir, "leftover.vec"))
    # SOFT_RESET accepted at 70 (the ADV stops a cycle early for it); the leftover write burst
    # holds the bus until edge 80. IRQ_MASK, DESC_LO, CTRL are accepted at 71, 72, 73 (real
    # cycles: the engine is not idle). The fetch waits for the bus: 80 + 80 = 160 -> 1600 ns.
    # PERF_CYCLES counts from the START edge: 160 - 73 = 87.
    irqs = [(r["ch"], r["level"], r["t"]) for r in recs if r["k"] == "irq"]
    c.eq("leftover irq edges", irqs, [(0, 1, 1600)])
    r = by_index(recs, "R")
    c.eq("leftover PERF_CYCLES", r[11]["val"], "0x%08x" % 87)
    c.eq("leftover STATUS", r[12]["val"], "0x00000002")


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    runner, vdir = sys.argv[1], sys.argv[2]
    c = Checker()
    check_basic(c, runner, vdir, 2, [])
    check_basic(c, runner, vdir, 5, ["lat_rd=5"])     # --param overrides the vector's P line
    check_error_and_time(c, runner, vdir)
    check_leftover(c, runner, vdir)
    print(f"vec smoke: {c.n - c.failed}/{c.n} checks passed")
    return 1 if c.failed else 0


if __name__ == "__main__":
    sys.exit(main())
