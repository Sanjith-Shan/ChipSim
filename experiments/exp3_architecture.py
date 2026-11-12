"""Experiment 3: an architecture question answered on the SystemC AT model, validated on RTL.

Question: how does aggregate copy throughput scale with the number of active channels, and how
do burst length and bus latency move the point where the shared bus flattens it?

Sweep (sc-at): active channels 1..4 x BURST field 0..4 (1, 2, 4, 8, 16 beats) x
lat_rd = lat_wr in LATS, for a FIXED total payload split evenly over the active channels
(`chipsim_sc_vec --bench channels=N,desc=K,len=L,burst=B`, all channels started at t = 0).
Two payload shapes: 48 descriptors of 4 KiB (192 KiB) and 192 descriptors of 256 B (48 KiB).

Per point: throughput = total bytes / completion time of the last channel (simulated), per-
channel completion times, PERF_CYCLES, and bus occupancy derived from the spec 5.1 burst costs
(sum over every burst of LAT + beats; bursts never overlap, spec 5.2) divided by the makespan.

Validation: the same emitted vector is replayed on the RTL (chipsim_rtl_vec) and the per-channel
completion times are compared. Full mode replays every point; --quick a spread subset of 12.

    python3 -m experiments.exp3_architecture [--quick] [-j 6]
"""

from __future__ import annotations

import argparse
import itertools
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from experiments.common import (CLK_NS, completion_ns, emit_bench, end_record, out_dir,
                                run_model, write_result)

SHAPES = {"4k": {"len": 4096, "total_desc": 48}, "256b": {"len": 256, "total_desc": 192}}
CHANNELS = [1, 2, 3, 4]
BURSTS = [0, 1, 2, 3, 4]
LATS = [1, 2, 4, 8, 16]
T_DEC = 2
FETCH_BEATS = 4


def bus_busy_cycles(n_desc: int, length: int, burst: int, lat_rd: int, lat_wr: int) -> int:
    """Spec 5.1 bus occupancy of one channel's work: fetch bursts + chunk read/write bursts.
    The bench's buffers are 4 KiB aligned, so chunking only depends on len and B."""
    B = 8 << min(burst, 4)
    per_desc = lat_rd + FETCH_BEATS
    rem, s = length, 0
    while rem:
        n = min(B, rem, 4096 - s % 4096)
        b = -(-n // 8)
        per_desc += (lat_rd + b) + (lat_wr + b)
        rem -= n
        s += n
    return n_desc * per_desc


def perf_cycles(records: list[dict]) -> int | None:
    lo = hi = None
    for r in records:
        if r.get("k") == "R" and r["off"] == "0x20":
            lo = int(r["val"], 16)
        if r.get("k") == "R" and r["off"] == "0x24":
            hi = int(r["val"], 16)
    return None if lo is None or hi is None else (hi << 32) | lo


def status_ok(records: list[dict], channels: int) -> bool:
    st = {r["off"]: int(r["val"], 16) for r in records if r.get("k") == "R"}
    return all(st.get(hex(0x104 + 0x40 * c)) == 0x2 for c in range(channels))


def point(shape: str, ch: int, burst: int, lat: int, work: Path, rtl: bool) -> dict:
    sp = SHAPES[shape]
    desc = sp["total_desc"] // ch
    spec = f"channels={ch},desc={desc},len={sp['len']},burst={burst}"
    params = {"lat_rd": lat, "lat_wr": lat}
    tag = f"{shape}_c{ch}_b{burst}_l{lat}"
    vec = work / f"{tag}.vec"
    emit_bench(spec, vec, params)
    at, _ = run_model("sc-at", vec, work / f"{tag}.at.jsonl", params)
    total = desc * sp["len"] * ch
    comp = completion_ns(at)
    makespan = max(comp.values())
    busy = ch * bus_busy_cycles(desc, sp["len"], burst, lat, lat)
    res = {"shape": shape, "channels": ch, "burst_field": burst, "burst_beats": 1 << burst,
           "lat": lat, "bench": spec, "total_bytes": total,
           "at": {"completion_ns": [comp[c] for c in range(ch)], "makespan_ns": makespan,
                  "throughput_MBps": round(total / makespan * 1e3, 3),
                  "perf_cycles": perf_cycles(at), "status_ok": status_ok(at, ch),
                  "end_t": end_record(at)["t"]},
           "bus_busy_cycles_spec": busy,
           "bus_occupancy": round(busy * CLK_NS / makespan, 4)}
    if rtl:
        rr, _ = run_model("rtl", vec, work / f"{tag}.rtl.jsonl", params)
        rc = completion_ns(rr)
        r_make = max(rc.values())
        errs = [comp[c] - rc[c] for c in range(ch)]
        res["rtl"] = {"completion_ns": [rc[c] for c in range(ch)], "makespan_ns": r_make,
                      "throughput_MBps": round(total / r_make * 1e3, 3),
                      "perf_cycles": perf_cycles(rr), "status_ok": status_ok(rr, ch)}
        res["at_minus_rtl_ns"] = errs
        res["at_vs_rtl_max_abs_pct"] = round(max(abs(e) / rc[c] * 100 for c, e in enumerate(errs)), 4)
    return res


def quick_subset(points: list[tuple]) -> set[tuple]:
    """12 points spread over the space (both shapes, every channel count, extremes of burst
    and latency)."""
    pick = [("4k", 1, 0, 1), ("4k", 2, 4, 16), ("4k", 3, 2, 4), ("4k", 4, 0, 16),
            ("4k", 4, 4, 1), ("4k", 2, 1, 8), ("256b", 1, 4, 16), ("256b", 2, 0, 2),
            ("256b", 3, 3, 1), ("256b", 4, 4, 2), ("256b", 4, 2, 8), ("256b", 1, 1, 4)]
    return set(pick)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--quick", action="store_true", help="the 12 validation points only")
    ap.add_argument("-j", type=int, default=4)
    args = ap.parse_args()
    space = list(itertools.product(SHAPES, CHANNELS, BURSTS, LATS))
    if args.quick:
        space = sorted(quick_subset(space))
    work = Path(tempfile.mkdtemp(prefix="exp3-", dir=out_dir()))
    with ThreadPoolExecutor(args.j) as pool:
        results = list(pool.map(lambda p: point(*p, work, True), space))
    errs = [abs(e) for r in results for e in r["at_minus_rtl_ns"]]
    data = {"sweep": {"shapes": SHAPES, "channels": CHANNELS, "burst_fields": BURSTS,
                      "lats": LATS},
            "points": results,
            "validation": {"points": len(results),
                           "channel_completions": len(errs),
                           "max_abs_err_ns": max(errs),
                           "exact": sum(1 for e in errs if e == 0),
                           "max_abs_err_pct": max(r["at_vs_rtl_max_abs_pct"] for r in results)},
            "work_dir": str(work)}
    write_result("exp3_architecture", data, args.quick)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
