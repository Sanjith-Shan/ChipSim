"""Experiment 5: software on the platform (build host only).

  1. dmatest volume: `scripts/run_dmatest.sh normal|debug --iterations N --out DIR` for every
     entry of RUNS (normal and debug kernels, several iteration counts), plus fault-injection
     runs (`--fault KIND:RATE`). From each summary.json: tests, failures, bytes, splats, the
     mid-copy abort test, driver error counts, pass/fail.
  2. Boot timeline: BOOTS boots to the shell with boot/tools/stamp_log.py (the docs/BOOT.md
     recipe), per-stage times from boot/tools/boot_timeline.py, median per stage.
     Clock: host monotonic ms since stamp_log.py started run_boot.sh (not guest time).

    python3 -m experiments.exp5_software [--quick] [--boots 5] [--skip-dmatest] [--skip-boot]
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import statistics
import time
from pathlib import Path

from experiments.common import REPO, run, write_result

RUNS = [  # (variant, iterations, fault or None)
    ("normal", 500, None), ("normal", 500, None), ("normal", 1000, None), ("normal", 200, None),
    ("debug", 200, None), ("debug", 100, None),
    ("normal", 200, "desc:5"), ("normal", 200, "src:1"), ("normal", 200, "dst:1"),
    ("debug", 100, "desc:5"),
]
QUICK_RUNS = [("normal", 50, None), ("normal", 50, "desc:5")]


def dmatest(variant: str, iters: int, fault: str | None, out: Path) -> dict:
    cmd = ["scripts/run_dmatest.sh", variant, "--iterations", str(iters), "--out", str(out)]
    if fault:
        cmd += ["--fault", fault]
    t0 = time.monotonic()
    p = run(cmd, timeout=3 * 3600)
    res = {"cmd": " ".join(cmd), "rc": p.returncode, "host_wall_s": round(time.monotonic() - t0, 1),
           "variant": variant, "iterations": iters, "fault": fault, "out": str(out.relative_to(REPO))}
    sp = out / "summary.json"
    if not sp.exists():
        res["error"] = "no summary.json"
        res["stderr_tail"] = p.stderr[-2000:]
        return res
    s = json.loads(sp.read_text())
    keep = ("tests", "failures", "bytes", "kernel", "qemu_version", "boot_s", "wall_s", "ok",
            "splats", "problems", "abort_test", "debugfs", "channels")
    res.update({k: s.get(k) for k in keep})
    res["passes"] = [{"name": x.get("name"), "wall_s": x.get("wall_s"),
                      "iterations": (x.get("params") or {}).get("iterations"),
                      "buf_size": (x.get("params") or {}).get("test_buf_size"),
                      "tests": sum(int(t["tests"]) for t in x.get("summaries", [])),
                      "failures": sum(int(t["failures"]) for t in x.get("summaries", []))}
                     for x in s.get("passes", [])]
    for k in ("errors", "transfers", "fault"):
        if k in s:
            res[k] = s[k]
    return res


def boot_timeline(boots: int, outdir: Path) -> dict:
    spec = importlib.util.spec_from_file_location("bt", REPO / "boot/tools/boot_timeline.py")
    bt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bt)
    logs, fails = [], []
    for i in range(1, boots + 1):
        log = outdir / f"boot-linux-{i}.log"
        cmd = ["boot/tools/stamp_log.py", "--timeout", "180", "--out", str(log),
               "--expect", "chipsim# ", "--send", "poweroff", "--expect", "reboot: Power down",
               "--", "scripts/run_boot.sh", "linux"]
        p = run(cmd, timeout=400)
        (logs if p.returncode == 0 and log.exists() else fails).append(
            str(log.relative_to(REPO)) if p.returncode == 0 else {"run": i, "rc": p.returncode,
                                                                 "stderr": p.stderr[-500:]})
    marks = [bt.stage_times(REPO / l) for l in logs]
    stages = []
    for i, (name, el, _) in enumerate(bt.STAGES):
        starts = [m[i] for m in marks if m[i] is not None]
        durs = [m[i + 1] - m[i] for m in marks
                if i + 1 < len(m) and m[i] is not None and m[i + 1] is not None]
        stages.append({"stage": name, "el": el,
                       "start_ms": [round(x, 1) for x in starts],
                       "start_ms_median": round(statistics.median(starts), 1) if starts else None,
                       "duration_ms": [round(x, 1) for x in durs],
                       "duration_ms_median": round(statistics.median(durs), 1) if durs else None,
                       "duration_ms_min": round(min(durs), 1) if durs else None,
                       "duration_ms_max": round(max(durs), 1) if durs else None})
    md = run(["python3", "boot/tools/boot_timeline.py", *logs]).stdout if logs else ""
    return {"clock": "host monotonic ms since stamp_log.py started scripts/run_boot.sh (not guest time)",
            "boots_requested": boots, "logs": logs, "failed": fails, "stages": stages,
            "timeline_markdown": md}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--boots", type=int, default=5)
    ap.add_argument("--skip-dmatest", action="store_true")
    ap.add_argument("--skip-boot", action="store_true")
    args = ap.parse_args()
    stamp = time.strftime("%Y%m%dT%H%M%S")
    base = REPO / "results" / "experiments" / f"exp5-{stamp}"
    base.mkdir(parents=True, exist_ok=True)
    data: dict = {}
    if not args.skip_dmatest:
        runs = []
        for k, (variant, iters, fault) in enumerate(QUICK_RUNS if args.quick else RUNS):
            tag = f"{k:02d}-{variant}-{iters}" + (f"-{fault.replace(':', '')}" if fault else "")
            r = dmatest(variant, iters, fault, base / tag)
            print(f"dmatest {tag}: rc={r['rc']} tests={r.get('tests')} failures={r.get('failures')}",
                  flush=True)
            runs.append(r)
        data["dmatest"] = runs
    if not args.skip_boot:
        data["boot"] = boot_timeline(2 if args.quick else args.boots, base)
    data["out_dir"] = str(base.relative_to(REPO))
    write_result("exp5_software", data, args.quick)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
