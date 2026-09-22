"""Runner registry and timing tolerances: the one place to change how a model is invoked.

Every runner follows the contract CLI: `<runner> --vec in.vec --out out.jsonl [--param k=v]`.
Override a command line with an environment variable `CHIPSIM_RUNNER_<NAME>` (name upper-cased,
`-` -> `_`, e.g. `CHIPSIM_RUNNER_SC_AT="/opt/sc/chipsim_sc_vec --style at"`) or with
`--runner name='cmd ...'` on the cross-check command line. `--runner` also adds new models.
"""

from __future__ import annotations

import os
import shlex
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CLK_NS = 10


def _work() -> str:
    return os.environ.get("CHIPSIM_WORK", str(Path.home() / "chipsim" / "work"))


def default_runners() -> dict[str, list[str]]:
    work = _work()
    return {
        "spec-py": [sys.executable, "-m", "vectors.specmodel_runner"],
        "qemu": [sys.executable, str(REPO / "qemu" / "run_vec.py")],
        "sc-lt": [f"{work}/out/systemc/chipsim_sc_vec", "--style", "lt"],
        "sc-at": [f"{work}/out/systemc/chipsim_sc_vec", "--style", "at"],
        "rtl": [f"{work}/out/rtl/chipsim_rtl_vec"],
    }


# Models that model bus contention (spec 5.2). Only these are compared on timing under
# contention, and only against each other (as a report, never a divergence).
CONTENTION_AWARE = {"sc-at", "rtl"}

# Default event-time tolerance between two models on single-channel vectors, in ns.
# spec-py, qemu, sc-lt and sc-at implement the same reference timing (spec 5.1): exact.
# The RTL runner (CONTRACT.md) does ops issued while idle for free and reads in zero time while
# busy, but a register write issued while a channel is busy costs one bus cycle, paid back at
# the next ADV/WAIT. Vectors issue at most one such write per time step (generator rule,
# vectors/tests/test_gen.py), so every RTL record is at most one cycle off. Measured on the
# directed set (results/crosscheck/v2): max |dt| = 10 ns for spec-py/sc-lt/sc-at vs rtl.
RTL_TOL_NS = 1 * CLK_NS


def runner_command(name: str, overrides: dict[str, str] | None = None) -> list[str]:
    overrides = overrides or {}
    if name in overrides:
        return shlex.split(overrides[name])
    env = os.environ.get("CHIPSIM_RUNNER_" + name.upper().replace("-", "_"))
    if env:
        return shlex.split(env)
    runners = default_runners()
    if name not in runners:
        raise KeyError(f"no runner for model {name!r}: pass --runner {name}='<command>'")
    return runners[name]


class Tolerances:
    """Event-time tolerance per unordered model pair. `overrides` maps "a:b" (a pair) or "a"
    (that model against every other) to ns."""

    def __init__(self, overrides: dict[str, int] | None = None) -> None:
        self.overrides = overrides or {}

    def ns(self, a: str, b: str) -> int:
        for key in (f"{a}:{b}", f"{b}:{a}", a, b):
            if key in self.overrides:
                return self.overrides[key]
        if a == b:
            return 0
        return RTL_TOL_NS if "rtl" in (a, b) else 0

    def cycles(self, a: str, b: str) -> int:
        return self.ns(a, b) // CLK_NS
