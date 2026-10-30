#!/usr/bin/env python3
"""Run one vector on one style and check irq rise times and register reads.

usage: vec_expect.py RUNNER STYLE VEC OUTDIR [ch:t_ns ...] [off=val ...]

`ch:t` expects the n-th listed rise of channel ch at t ns (rises in order per channel);
`off=val` expects every R of that offset to read val.
"""
import json
import os
import subprocess
import sys


def main():
    runner, style, vec, outdir, *expect = sys.argv[1:]
    os.makedirs(outdir, exist_ok=True)
    out = os.path.join(outdir, os.path.basename(vec) + f".{style}.jsonl")
    subprocess.run([runner, "--style", style, "--vec", vec, "--out", out], check=True)
    recs = [json.loads(line) for line in open(out)]
    rises = {}
    for r in recs:
        if r["k"] == "irq" and r["level"] == 1:
            rises.setdefault(r["ch"], []).append(r["t"])
    reads = {int(r["off"], 16): int(r["val"], 16) for r in recs if r["k"] == "R"}
    want_rises, bad = {}, []
    for e in expect:
        if ":" in e:
            ch, t = e.split(":")
            want_rises.setdefault(int(ch), []).append(int(t))
        else:
            off, val = (int(x, 0) for x in e.split("="))
            if reads.get(off) != val:
                bad.append(f"R {off:#x}: got {reads.get(off)}, want {val:#x}")
    for ch, ts in want_rises.items():
        if rises.get(ch, [])[: len(ts)] != ts:
            bad.append(f"irq {ch} rises {rises.get(ch)}, want {ts}")
    for b in bad:
        print(b)
    print(f"{os.path.basename(vec)} ({style}): {'FAIL' if bad else 'ok'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
