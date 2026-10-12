"""StageResult and the per-run context every stage receives."""

from __future__ import annotations

from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from harness.common import out_dir, rel

# Status values. Only "pass" lets the ladder continue.
PASS, FAIL, HANG, TIMEOUT, ERROR, SKIP, NOT_RUN = (
    "pass", "fail", "hang", "timeout", "error", "skip", "not-run")


@dataclass
class StageResult:
    stage: str
    status: str
    duration_s: float = 0.0
    reason: str = ""                      # one line; empty on pass
    counts: dict[str, int] = field(default_factory=dict)
    artifacts: dict[str, str] = field(default_factory=dict)   # name -> repo-relative path
    metrics: dict[str, Any] = field(default_factory=dict)
    triage: str | None = None             # path of triage.md, when one was written

    @property
    def ok(self) -> bool:
        return self.status in (PASS, SKIP)

    def add(self, name: str, path: Path) -> None:
        self.artifacts[name] = rel(path)

    def to_json(self) -> dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_json(cls, d: dict[str, Any]) -> "StageResult":
        return cls(**{k: d[k] for k in cls.__dataclass_fields__ if k in d})


@dataclass
class Context:
    """Everything that varies between ladder runs. The defaults are the good build."""
    run_dir: Path
    qemu: Path = field(default_factory=lambda: out_dir() / "qemu" / "bin" / "qemu-system-aarch64")
    qtest: Path = field(default_factory=lambda: out_dir() / "qemu" / "tests" / "chipsim-dma-test")
    qemu_args: list[str] = field(default_factory=list)   # e.g. fault-injection -global options
    baremetal_bin: Path | None = None                    # None: run_boot.sh's default
    trace: bool = False
    jobs: int = 3
    random: int = 0           # extra constrained-random vectors for the crosscheck stage
    seed: int = 1
    timeout_scale: float = 1.0
    quiet: bool = False

    def stage_dir(self, stage: str) -> Path:
        d = self.run_dir / stage
        d.mkdir(parents=True, exist_ok=True)
        return d

    def qemu_env(self) -> dict[str, str]:
        return {"CHIPSIM_QEMU": str(self.qemu)}
