"""Experiment 2: simulation speed vs timing accuracy of the five models.

Every model runs the SAME vectors: each workload is generated once with
`chipsim_sc_vec --bench SPEC --emit-vec` and replayed on spec-py, qemu, sc-lt (several quanta,
with and without DMI), sc-at and rtl through their contract runners.

Speed: each (model config, workload) is run REPEATS times; the runner's own `wall_s` (time
around its op loop) gives simulated-ns per wall-second and transfers (descriptors) per
wall-second. Median, min, max and spread are reported. qemu's `wall_s` also contains QEMU's
start-up and the qtest handshake (run_vec.py starts its clock before launching QEMU), so the
script also times an empty vector on qemu and reports qemu both raw and with that median
start-up subtracted.

Accuracy: per-channel completion time (rising edge of the channel's irq line) of every model
config vs rtl, the cycle-accurate reference, on the uncontended and the contended workloads:
mean and max error in cycles and %.

What the LT quantum trades: a `poll` workload (one channel, CH_BYTES_DONE and CH_DESC_COUNT
read every POLL_NS while BUSY) shows the mid-flight observables that degrade with the quantum
(systemc/README.md), against rtl.

    python3 -m experiments.exp2_speed_accuracy [--quick] [--repeats 5]
"""

from __future__ import annotations

import argparse
import statistics
import tempfile
from pathlib import Path

from experiments.common import (CLK_NS, completion_ns, emit_bench, end_record, load_jsonl,
                                out_dir, run_model, summary_stats, write_result)

WORKLOADS = {
    # name: (bench spec, contended?)
    "small": ("channels=1,desc=256,len=64,burst=4", False),     # many small transfers
    "large": ("channels=1,desc=14,len=1048576,burst=4", False),  # few large (14 MiB)
    "contended": ("channels=4,desc=64,len=16384,burst=4", True),  # 4 channels on one bus (4 MiB)
}
QUICK_WORKLOADS = {
    "small": ("channels=1,desc=64,len=64,burst=4", False),
    "large": ("channels=1,desc=2,len=65536,burst=4", False),
    "contended": ("channels=4,desc=4,len=4096,burst=4", True),
}
POLL = ("channels=1,desc=4,len=65536,burst=4", 5000)  # bench, poll period (ns)
QUANTA = [10, 100, 1000, 10000, 100000, 1000000]


def configs(quick: bool) -> list[tuple[str, str, list[str]]]:
    """(label, model, extra runner args)."""
    q = [10, 1000, 100000] if quick else QUANTA
    c = [("spec-py", "spec-py", []), ("qemu", "qemu", [])]
    for n in q:
        c.append((f"sc-lt q={n}ns", "sc-lt", ["--quantum-ns", str(n)]))
        c.append((f"sc-lt q={n}ns no-dmi", "sc-lt", ["--quantum-ns", str(n), "--no-dmi"]))
    c += [("sc-at", "sc-at", []), ("rtl", "rtl", [])]
    return c


def make_poll_vec(src: Path, dst: Path, period_ns: int, until_ns: int) -> int:
    """Insert `ADV period; R CH_BYTES_DONE; R CH_DESC_COUNT` (channel 0) before the first WAIT
    of a bench vector, until `until_ns`. Returns the number of polls."""
    lines = src.read_text().splitlines()
    i = next(k for k, l in enumerate(lines) if l.startswith("WAIT"))
    polls = []
    t = period_ns
    while t < until_ns:
        polls += [f"ADV {period_ns}", "R 0x118", "R 0x11c"]
        t += period_ns
    dst.write_text("\n".join(lines[:i] + polls + lines[i:]) + "\n")
    return len(polls) // 3


def poll_reads(records: list[dict]) -> list[tuple[int, str, int]]:
    return [(r["i"], r["off"], int(r["val"], 16)) for r in records
            if r.get("k") == "R" and r["off"] in ("0x118", "0x11c")]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--models", default="", help="comma list of config labels to keep (debug)")
    args = ap.parse_args()
    reps = 2 if args.quick else args.repeats
    wls = QUICK_WORKLOADS if args.quick else WORKLOADS
    cfgs = configs(args.quick)
    if args.models:
        keep = set(args.models.split(","))
        cfgs = [c for c in cfgs if c[0] in keep or c[1] in keep]
    work = Path(tempfile.mkdtemp(prefix="exp2-", dir=out_dir()))
    params = {"lat_rd": 2, "lat_wr": 2}

    # QEMU start-up cost: an empty vector.
    empty = work / "empty.vec"
    empty.write_text("END\n")
    qemu_startup = []
    if any(m == "qemu" for _, m, _ in cfgs):
        for k in range(reps):
            recs, _ = run_model("qemu", empty, work / f"empty.qemu.{k}.jsonl", params)
            qemu_startup.append(end_record(recs)["wall_s"])

    workloads: dict = {}
    for wname, (spec, contended) in wls.items():
        vec = work / f"{wname}.vec"
        emit_bench(spec, vec, params)
        ch = int(spec.split("channels=")[1].split(",")[0])
        desc = int(spec.split("desc=")[1].split(",")[0])
        length = int(spec.split("len=")[1].split(",")[0])
        entry = {"bench": spec, "contended": contended, "transfers": ch * desc,
                 "bytes": ch * desc * length, "configs": {}}
        for label, model, extra in cfgs:
            walls, comps, ends = [], None, None
            for k in range(reps):
                recs, host_s = run_model(model, vec, work / f"{wname}.{label.replace(' ', '_')}.{k}.jsonl",
                                         params, extra)
                e = end_record(recs)
                walls.append(e["wall_s"])
                c = completion_ns(recs)
                if comps is None:
                    comps, ends = c, e["t"]
                elif c != comps or e["t"] != ends:
                    raise RuntimeError(f"{label} not deterministic on {wname}")
            st = summary_stats(walls)
            cfg = {"model": model, "args": extra, "wall_s": walls, "wall_s_stats": st,
                   "sim_ns": ends, "completion_ns": [comps[c] for c in sorted(comps)]}
            med = st["median"]
            if med > 0:
                cfg["sim_ns_per_wall_s"] = round(ends / med)
                cfg["transfers_per_wall_s"] = round(entry["transfers"] / med, 1)
            if model == "qemu" and qemu_startup:
                net = med - statistics.median(qemu_startup)
                cfg["wall_s_minus_startup"] = round(net, 4)
                if net > 0:
                    cfg["sim_ns_per_wall_s_minus_startup"] = round(ends / net)
                    cfg["transfers_per_wall_s_minus_startup"] = round(entry["transfers"] / net, 1)
            entry["configs"][label] = cfg
            print(f"{wname:10s} {label:24s} median {med:.4f}s spread {st['spread_pct']}%", flush=True)
        # timing error vs rtl
        ref = entry["configs"].get("rtl")
        if ref:
            for label, cfg in entry["configs"].items():
                errs = [m - r for m, r in zip(cfg["completion_ns"], ref["completion_ns"])]
                pct = [100.0 * e / r for e, r in zip(errs, ref["completion_ns"])]
                cfg["err_vs_rtl"] = {
                    "per_channel_ns": errs,
                    "mean_abs_cycles": round(statistics.fmean(abs(e) for e in errs) / CLK_NS, 2),
                    "max_abs_cycles": max(abs(e) for e in errs) // CLK_NS,
                    "mean_abs_pct": round(statistics.fmean(abs(p) for p in pct), 3),
                    "max_abs_pct": round(max(abs(p) for p in pct), 3)}
        workloads[wname] = entry

    # Mid-flight observables vs quantum (single run each: deterministic).
    pspec, period = POLL
    if args.quick:
        pspec = "channels=1,desc=2,len=16384,burst=4"
    base = work / "poll_base.vec"
    first = emit_bench(pspec, base, params)
    until = completion_ns(first)[0]
    pvec = work / "poll.vec"
    npolls = make_poll_vec(base, pvec, period, until)
    poll: dict = {"bench": pspec, "period_ns": period, "polls": npolls, "configs": {}}
    ref_reads = None
    order = [c for c in cfgs if c[1] == "rtl"] + [c for c in cfgs if c[1] != "rtl"]
    for label, model, extra in order:
        recs, _ = run_model(model, pvec, work / f"poll.{label.replace(' ', '_')}.jsonl", params, extra)
        reads = poll_reads(recs)
        if ref_reads is None:
            ref_reads = reads
        diffs = [(a[2] - b[2], a[1]) for a, b in zip(reads, ref_reads)]
        bd = [d for d, off in diffs if off == "0x118"]
        dc = [d for d, off in diffs if off == "0x11c"]
        poll["configs"][label] = {
            "bytes_done_reads": len(bd),
            "bytes_done_differ": sum(1 for d in bd if d),
            "bytes_done_max_ahead": max(bd), "bytes_done_max_behind": -min(bd),
            "bytes_done_mean_abs": round(statistics.fmean(abs(d) for d in bd), 1),
            "desc_count_differ": sum(1 for d in dc if d),
            "completion_ns": completion_ns(recs)[0]}
        print(f"poll {label:24s} {poll['configs'][label]}", flush=True)
    poll["rtl_completion_ns"] = rc = completion_ns(load_jsonl(work / "poll.rtl.jsonl"))[0]
    for c in poll["configs"].values():
        c["completion_err_vs_rtl_ns"] = c["completion_ns"] - rc

    write_result("exp2_speed_accuracy", {"repeats": reps, "params": params,
                                         "qemu_startup_wall_s": qemu_startup,
                                         "workloads": workloads, "poll": poll,
                                         "work_dir": str(work)}, args.quick)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
