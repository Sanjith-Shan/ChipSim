"""Find vectors and run them on models through the contract runner CLI."""

from __future__ import annotations

import json
import os
import subprocess
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from harness.crosscheck.models import REPO, runner_command
from vectors.vecfile import Op, load


@dataclass
class Vector:
    name: str
    path: Path
    ops: list[Op]
    sidecar: dict[str, Any] | None

    @property
    def contended(self) -> bool:
        return (self.sidecar or {}).get("profile") == "contended"

    @property
    def leftover(self) -> bool:
        """Restarts inside a leftover-burst window (spec 5.2): contention-modelling models
        start that chain later, by design."""
        return bool((self.sidecar or {}).get("leftover_restarts"))

    def timing_free(self, model: str, contention_aware: set[str]) -> bool:
        """True when this model's times on this vector are not comparable to reference timing."""
        return self.contended or (self.leftover and model in contention_aware)


@dataclass
class RunResult:
    model: str
    vector: str
    out: Path
    records: list[dict] = field(default_factory=list)
    returncode: int = 0
    host_s: float = 0.0
    error: str = ""

    @property
    def ok(self) -> bool:
        return not self.error


def collect_vectors(paths: list[Path], compile_dir: Path) -> list[Vector]:
    """`.vec` files (with an optional `<name>.expect.json` next to them), directories of them,
    and YAML sources, which are compiled into `compile_dir` first."""
    vec_paths: list[Path] = []
    for p in paths:
        if p.is_dir():
            yamls = sorted(p.glob("*.yaml"))
            if yamls:
                from vectors.compile import compile_file
                for y in yamls:
                    vec, _ = compile_file(y).write(compile_dir / p.name)
                    vec_paths.append(vec)
            vec_paths += sorted(p.glob("*.vec"))
        elif p.suffix in (".yaml", ".yml"):
            from vectors.compile import compile_file
            vec, _ = compile_file(p).write(compile_dir / p.parent.name)
            vec_paths.append(vec)
        else:
            vec_paths.append(p)
    vectors: list[Vector] = []
    seen: set[str] = set()
    for vp in vec_paths:
        if vp.stem in seen:
            raise SystemExit(f"duplicate vector name {vp.stem!r} ({vp})")
        seen.add(vp.stem)
        side_path = vp.with_name(vp.stem + ".expect.json")
        sidecar = json.loads(side_path.read_text()) if side_path.exists() else None
        vectors.append(Vector(vp.stem, vp, load(vp), sidecar))
    return vectors


def load_records(path: Path) -> list[dict]:
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def run_model(model: str, vec_path: Path, out: Path, overrides: dict[str, str] | None = None,
              params: list[str] | None = None, timeout_s: float = 900.0) -> RunResult:
    cmd = runner_command(model, overrides) + ["--vec", str(vec_path), "--out", str(out)]
    for p in params or []:
        cmd += ["--param", p]
    out.parent.mkdir(parents=True, exist_ok=True)
    res = RunResult(model, vec_path.stem, out)
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(filter(None, [str(REPO), env.get("PYTHONPATH", "")]))
    t0 = time.perf_counter()
    try:
        proc = subprocess.run(cmd, cwd=REPO, env=env, capture_output=True, text=True,
                              timeout=timeout_s)
        res.returncode = proc.returncode
        if proc.stderr:
            out.with_suffix(".stderr.txt").write_text(proc.stderr)
        if proc.returncode != 0:
            res.error = f"exit {proc.returncode}: {proc.stderr.strip()[-500:]}"
    except FileNotFoundError:
        res.error = f"runner not found: {cmd[0]}"
    except subprocess.TimeoutExpired:
        res.error = f"runner timed out after {timeout_s:.0f} s"
    res.host_s = time.perf_counter() - t0
    if not res.error:
        try:
            res.records = load_records(out)
        except (OSError, json.JSONDecodeError) as exc:
            res.error = f"unreadable result file: {exc}"
        else:
            if not res.records or res.records[-1].get("k") != "end":
                res.error = "result has no `end` record"
    return res

