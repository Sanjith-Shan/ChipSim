"""Print the RESULTS.md tables from the experiment JSONs (no numbers typed by hand).

    python3 -m experiments.tables exp1 experiments/data/exp1_agreement.json
    python3 -m experiments.tables exp2 experiments/data/exp2_speed_accuracy.json
    python3 -m experiments.tables exp3 experiments/data/exp3_architecture.json
    python3 -m experiments.tables exp4 experiments/data/exp4_ladder.json
    python3 -m experiments.tables exp5 experiments/data/exp5_software.json
"""

from __future__ import annotations

import json
import sys
from pathlib import Path


def exp1(d: dict) -> None:
    x = d["crosscheck"]
    vc = d["vector_classes"]
    print(f"command: {d['command']}  host: {d['host']['cpu']} ({d['host']['system']})")
    print("| Origin | single | contended | leftover | total |\n|---|---|---|---|---|")
    for o in ("directed", "random"):
        c = vc[o]
        print(f"| {o} | {c.get('single', 0)} | {c.get('contended', 0)} | {c.get('leftover', 0)} | {sum(c.values())} |")
    cov = d["coverage"]
    print(f"\ncoverage {cov['hit']}/{cov['bins']} ({cov['percent']}%), missing {cov['missing']}")
    print(f"vectors {x['vectors']} clean {x['vectors_clean']} runs {x['runs']} excluded "
          f"{x['runs_excluded_by_vector']} divergences {x['divergences_total']} {x['divergences_by_class']}")
    for dv in d["divergences"]:
        print("  ", dv["vector"], dv["models"], dv["classes"], dv["first"][:120])
    print("\n| Pair | Class | Records | Tolerance (ns) | Max abs (ns) | Mean abs (ns) | Within tol |\n|---|---|---|---|---|---|---|")
    for cls, key in (("single (exact)", "timing_single_channel"),
                     ("contended (report)", "timing_contended_report"),
                     ("leftover (report)", "timing_leftover_report")):
        for pair, s in x[key].items():
            if s["n"]:
                print(f"| {pair} | {cls} | {s['n']} | {s['tolerance_ns']} | {s['max_abs_ns']} | "
                      f"{s['mean_abs_ns']} | {s['within_tolerance']} |")
    print("\nwall:", x["wall_time"], "crosscheck_wall_s", d["crosscheck_wall_s"])
    print("history:", d["history_counts"])


def exp2(d: dict) -> None:
    w = d["workloads"]
    print(f"command: {d['command']}  host: {d['host']['cpu']}, {d['host']['cpus']} cpus, "
          f"{d['host']['release']}, loadavg at end {d['host']['loadavg']}; repeats {d['repeats']}")
    print(f"qemu empty-vector start-up: median {sorted(d['qemu_startup_wall_s'])[len(d['qemu_startup_wall_s']) // 2]} s")
    for name in ("small", "large", "contended"):
        e = w[name]
        print(f"\n{name}: {e['bench']} ({e['transfers']} descriptors, {e['bytes']} bytes)")
        print("| Model | wall s median [min..max] | spread | sim-ns / wall-s | descriptors / wall-s | "
              "completion err vs rtl: mean / max cycles (max %) |\n|---|---|---|---|---|---|")
        for label, c in e["configs"].items():
            st, er = c["wall_s_stats"], c["err_vs_rtl"]
            extra = ""
            if "wall_s_minus_startup" in c:
                extra = (f" (minus start-up: {c['wall_s_minus_startup']:.3f} s, "
                         f"{c.get('sim_ns_per_wall_s_minus_startup', 0):,} sim-ns/s, "
                         f"{c.get('transfers_per_wall_s_minus_startup', 0):,} desc/s)")
            print(f"| {label} | {st['median']:.4g} [{st['min']:.4g}..{st['max']:.4g}]{extra} | "
                  f"{st['spread_pct']}% | {c['sim_ns_per_wall_s']:,} | {c['transfers_per_wall_s']:,} | "
                  f"{er['mean_abs_cycles']:g} / {er['max_abs_cycles']:g} ({er['max_abs_pct']}%) |")
    p = d["poll"]
    print(f"\npoll: {p['bench']}, every {p['period_ns']} ns, {p['polls']} polls, rtl done {p['rtl_completion_ns']}")
    print("| Model | CH_BYTES_DONE reads differing from rtl | max ahead (bytes) | mean abs (bytes) | "
          "CH_DESC_COUNT differing | completion vs rtl (ns) |\n|---|---|---|---|---|---|")
    for label, c in p["configs"].items():
        print(f"| {label} | {c['bytes_done_differ']} / {c['bytes_done_reads']} | {c['bytes_done_max_ahead']} | "
              f"{c['bytes_done_mean_abs']} | {c['desc_count_differ']} | {c['completion_err_vs_rtl_ns']} |")


def exp3(d: dict) -> None:
    P = d["points"]

    def g(s, c, b, lat):
        return next(p for p in P if p["shape"] == s and p["channels"] == c
                    and p["burst_field"] == b and p["lat"] == lat)
    print(f"command: {d['command']}  host: {d['host']['cpu']}; validation {d['validation']}")
    for s in ("4k", "256b"):
        print(f"\nshape {s}: throughput MB/s (simulated), 4 channels; in brackets 1 channel")
        print("| max burst \\ LAT | " + " | ".join(str(l) for l in d["sweep"]["lats"]) + " |")
        print("|---" * (1 + len(d["sweep"]["lats"])) + "|")
        for b in d["sweep"]["burst_fields"]:
            cells = [f"{g(s, 4, b, l)['at']['throughput_MBps']:.1f} ({g(s, 1, b, l)['at']['throughput_MBps']:.1f})"
                     for l in d["sweep"]["lats"]]
            print(f"| {1 << b} beats | " + " | ".join(cells) + " |")
        gains = [(g(s, 4, b, l)["at"]["throughput_MBps"] / g(s, 1, b, l)["at"]["throughput_MBps"] - 1) * 100
                 for b in d["sweep"]["burst_fields"] for l in d["sweep"]["lats"]]
        g24 = [(g(s, 4, b, l)["at"]["throughput_MBps"] / g(s, 2, b, l)["at"]["throughput_MBps"] - 1) * 100
               for b in d["sweep"]["burst_fields"] for l in d["sweep"]["lats"]]
        occ = [g(s, 1, b, l)["bus_occupancy"] for b in d["sweep"]["burst_fields"] for l in d["sweep"]["lats"]]
        print(f"gain 1->4 channels: {min(gains):.2f}% .. {max(gains):.2f}%; 2->4: {min(g24):.3f}% .. "
              f"{max(g24):.3f}%; bus occupancy with 1 channel {min(occ):.4f} .. {max(occ):.4f}")
        print("per-channel completion, BURST 16 beats, LAT 2:")
        for c in (1, 2, 3, 4):
            p = g(s, c, 4, 2)
            print(f"  {c} ch: {p['at']['completion_ns']} ns (rtl {p['rtl']['completion_ns']}), "
                  f"{p['at']['throughput_MBps']} MB/s, occupancy {p['bus_occupancy']}")


def exp4(d: dict) -> None:
    print(f"command: {d['command']}  host: {d['host']['cpu']}; {d['passed_end_to_end']}/{d['runs']} end to end")
    print(d["report_markdown"])
    for l in d["ladders"]:
        if l.get("status") != "pass":
            print("FAILED RUN", l["run"], l.get("first_failure"))
    inj = d.get("inject")
    if inj:
        print(f"inject rc {inj['rc']} dir {inj['dir']} wall {inj['host_wall_s']} s")
        print("| Scenario | Injected | Caught by (status) | Detection (s) | Reason / triage |\n|---|---|---|---|---|")
        for r in inj.get("rows", []):
            print(f"| {r['scenario']} | {r.get('title', '')} | {r.get('caught_by')} ({r.get('status')}) | "
                  f"{r.get('detection_s')} | {str(r.get('reason', ''))[:140]} |")
        for ex in inj.get("triage_excerpts", []):
            print(f"\n--- {ex['scenario']}: {ex['path']}\n{ex['text'][:1800]}")


def exp5(d: dict) -> None:
    print(f"command: {d['command']}  host: {d['host']['cpu']}")
    print("| Kernel | Iterations | Fault | Tests | Failures | Bytes | Driver transfers / errors | PERF_BYTES | Abort test | Splats | Result |\n|---|---|---|---|---|---|---|---|---|---|---|")
    for r in d.get("dmatest", []):
        ab = r.get("abort_test") or {}
        lines = ab.get("lines") or []
        abs_ = (f"{sum(1 for l in lines if l.get('res') == 'PASS')}/{len(lines)} PASS, aborted at "
                + ", ".join(l["msg"].split()[2] for l in lines) + f"; IRQ_STATUS {ab.get('irq_status')}") if lines else "-"
        dfs = (r.get("debugfs") or {})
        errs = sum(c.get("errors", 0) for c in dfs.get("channels", [])) if dfs else None
        xfers = sum(c.get("transfers", 0) for c in dfs.get("channels", [])) if dfs else None
        perf_ok = dfs.get("perf_bytes") == sum(c.get("bytes", 0) for c in dfs.get("channels", [])) if dfs else None
        print(f"| {r['variant']} | {r['iterations']} | {r['fault'] or '-'} | {r.get('tests')} | "
              f"{r.get('failures')} | {r.get('bytes')} | {xfers} / {errs} | perf_bytes==driver {perf_ok} | {abs_} | "
              f"{len(r.get('splats') or [])} | {'PASS' if r.get('ok') else 'FAIL'} rc={r['rc']} wall {r.get('wall_s')} s"
              f" {r.get('problems') or ''} |")
    b = d.get("boot")
    if b:
        print(f"\nboot: clock = {b['clock']}; {len(b['logs'])} boots ok, failed {b['failed']}")
        print("| Stage | EL | start (ms, median) | duration (ms, median) | min | max |\n|---|---|---|---|---|---|")
        for s in b["stages"]:
            print(f"| {s['stage']} | {s['el']} | {s['start_ms_median']} | {s['duration_ms_median']} | "
                  f"{s['duration_ms_min']} | {s['duration_ms_max']} |")


if __name__ == "__main__":
    globals()[sys.argv[1]](json.loads(Path(sys.argv[2]).read_text()))
