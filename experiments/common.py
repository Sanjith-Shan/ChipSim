"""Shared helpers for the experiment scripts (stdlib only).

Every script writes one JSON file under the output directory:
  - `$CHIPSIM_EXP_OUT` if set,
  - else `$CHIPSIM_WORK/results/experiments` on macOS (keep run output out of the repo),
  - else `results/experiments` (the build host, where results/ survives tree syncs).
The JSON carries the exact command line, the host description and every raw measurement, so
each number in RESULTS.md can be traced back to it.
"""

from __future__ import annotations

import datetime as dt
import json
import os
import platform
import shlex
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Sequence

REPO = Path(__file__).resolve().parents[1]
CLK_NS = 10


def work_dir() -> Path:
    return Path(os.environ.get("CHIPSIM_WORK", str(Path.home() / "chipsim" / "work")))


def out_dir() -> Path:
    if os.environ.get("CHIPSIM_EXP_OUT"):
        p = Path(os.environ["CHIPSIM_EXP_OUT"])
    elif platform.system() == "Darwin":
        p = work_dir() / "results" / "experiments"
    else:
        p = REPO / "results" / "experiments"
    p.mkdir(parents=True, exist_ok=True)
    return p


def runners() -> dict[str, list[str]]:
    w = work_dir()
    return {
        "spec-py": [sys.executable, "-m", "vectors.specmodel_runner"],
        "qemu": [sys.executable, str(REPO / "qemu" / "run_vec.py")],
        "sc-lt": [str(w / "out/systemc/chipsim_sc_vec"), "--style", "lt"],
        "sc-at": [str(w / "out/systemc/chipsim_sc_vec"), "--style", "at"],
        "rtl": [str(w / "out/rtl/chipsim_rtl_vec")],
    }


def host_info() -> dict[str, Any]:
    cpu = platform.processor() or platform.machine()
    try:
        if platform.system() == "Darwin":
            cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], text=True,
                                 capture_output=True).stdout.strip() or cpu
        else:
            for line in Path("/proc/cpuinfo").read_text().splitlines():
                if line.startswith("model name"):
                    cpu = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    try:
        load = list(os.getloadavg())
    except OSError:
        load = []
    return {"hostname": platform.node(), "system": platform.system(),
            "release": platform.release(), "machine": platform.machine(), "cpu": cpu,
            "cpus": os.cpu_count(), "loadavg": [round(x, 2) for x in load],
            "python": platform.python_version()}


def run(cmd: Sequence[str], timeout: float | None = None, cwd: Path = REPO,
        env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    e = dict(os.environ)
    e.setdefault("PYTHONPATH", str(REPO))
    if env:
        e.update(env)
    return subprocess.run(list(cmd), cwd=cwd, text=True, capture_output=True, timeout=timeout,
                          env=e)


def run_model(model: str, vec: Path, out: Path, params: dict[str, int] | None = None,
              extra: Sequence[str] = (), timeout: float = 3600) -> tuple[list[dict], float]:
    """Run one vector on one model; return (records, host seconds). Raises on failure."""
    cmd = list(runners()[model]) + list(extra) + ["--vec", str(vec), "--out", str(out)]
    for k, v in (params or {}).items():
        cmd += ["--param", f"{k}={v}"]
    t0 = time.monotonic()
    p = run(cmd, timeout=timeout)
    host_s = time.monotonic() - t0
    if p.returncode != 0:
        raise RuntimeError(f"{model} failed (rc={p.returncode}): {shlex.join(cmd)}\n"
                           f"{p.stderr[-2000:]}")
    return load_jsonl(out), host_s


def load_jsonl(path: Path) -> list[dict]:
    return [json.loads(l) for l in Path(path).read_text().splitlines() if l.strip()]


def emit_bench(spec: str, vec: Path, params: dict[str, int] | None = None) -> list[dict]:
    """Generate the --bench workload as a .vec file (and run it once on sc-at)."""
    vec.parent.mkdir(parents=True, exist_ok=True)
    out = vec.with_suffix(".emit.jsonl")
    cmd = runners()["sc-at"] + ["--bench", spec, "--emit-vec", str(vec), "--out", str(out)]
    for k, v in (params or {}).items():
        cmd += ["--param", f"{k}={v}"]
    p = run(cmd)
    if p.returncode != 0:
        raise RuntimeError(f"emit failed: {shlex.join(cmd)}\n{p.stderr}")
    return load_jsonl(out)


def completion_ns(records: list[dict]) -> dict[int, int]:
    """Time of the first rising edge of each channel's irq line (the bench unmasks DONE only)."""
    done: dict[int, int] = {}
    for r in records:
        if r.get("k") == "irq" and r.get("level") == 1 and r["ch"] not in done:
            done[r["ch"]] = r["t"]
    return done


def end_record(records: list[dict]) -> dict:
    assert records and records[-1].get("k") == "end", "no end record"
    return records[-1]


def summary_stats(xs: list[float]) -> dict[str, float]:
    xs = sorted(xs)
    return {"n": len(xs), "median": statistics.median(xs), "min": xs[0], "max": xs[-1],
            "spread_pct": round(100.0 * (xs[-1] - xs[0]) / statistics.median(xs), 2)
            if statistics.median(xs) else 0.0}


def write_result(name: str, data: dict[str, Any], quick: bool) -> Path:
    data = {"experiment": name, "quick": quick,
            "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
            "command": shlex.join([Path(sys.executable).name, "-m",
                                   f"experiments.{Path(sys.argv[0]).stem}", *sys.argv[1:]]),
            "host": host_info(), **data}
    path = out_dir() / f"{name}{'-quick' if quick else ''}.json"
    path.write_text(json.dumps(data, indent=1) + "\n")
    print(f"wrote {path}")
    return path
