#!/usr/bin/env python3
"""Run one vector on the LT and the AT platform and require identical results.

usage: vec_lt_vs_at.py RUNNER (VEC | --bench SPEC) OUTDIR

Every JSON-lines record must match, except the header's model name and options and the
end record's wall_s. Single-channel vectors only: under contention LT and AT differ by
design (REGISTERS.md 5.2).
"""
import json
import os
import subprocess
import sys


def run(runner, source, style, outdir, tag):
    out = os.path.join(outdir, f"{tag}.{style}.jsonl")
    subprocess.run([runner, "--style", style, *source, "--out", out], check=True)
    with open(out) as f:
        records = [json.loads(line) for line in f]
    for r in records:
        if r["k"] == "hdr":
            r.pop("model")
            r.pop("opts")
        elif r["k"] == "end":
            r.pop("wall_s")
    return records


def main():
    runner, *rest = sys.argv[1:]
    if rest[0] == "--bench":
        source, tag, outdir = rest[:2], "bench-" + rest[1].replace(",", "_"), rest[2]
    else:
        source, outdir = ["--vec", rest[0]], rest[1]
        tag = os.path.splitext(os.path.basename(rest[0]))[0]
    os.makedirs(outdir, exist_ok=True)
    lt = run(runner, source, "lt", outdir, tag)
    at = run(runner, source, "at", outdir, tag)
    if lt != at:
        for i, (a, b) in enumerate(zip(lt, at)):
            if a != b:
                print(f"record {i} differs:\n  lt {a}\n  at {b}")
                break
        else:
            print(f"record counts differ: lt {len(lt)}, at {len(at)}")
        return 1
    if lt[-1]["k"] != "end":
        print("no end record")
        return 1
    print(f"{tag}: {len(lt)} records identical in lt and at, end t={lt[-1]['t']} ns")
    return 0


if __name__ == "__main__":
    sys.exit(main())
