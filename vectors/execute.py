"""Run a vector on a SpecModel and produce contract result records (JSON-lines dicts)."""

from __future__ import annotations

import time
from typing import Callable, Iterable

from vectors.specmodel import SpecModel
from vectors.vecfile import Op, fnv1a64, params_of

SPEC_VERSION = "1.0"
DEFAULT_PARAMS = {"lat_rd": 2, "lat_wr": 2}


def resolve_params(ops: Iterable[Op], overrides: dict[str, int] | None = None) -> dict[str, int]:
    """Defaults, then the vector's P lines, then command-line overrides."""
    params = dict(DEFAULT_PARAMS)
    params.update(params_of(ops))
    params.update(overrides or {})
    return params


class Executor:
    """Applies ops one at a time to a model and collects the records a runner would write.
    The generator uses it to build vectors while watching the model's state."""

    def __init__(self, model: SpecModel) -> None:
        self.model = model
        self.records: list[dict] = []
        self.index = 0

    def _drain_irq(self) -> None:
        for e in self.model.irq_log:
            self.records.append({"k": "irq", "ch": e.ch, "level": e.level, "t": e.t})
        self.model.irq_log.clear()

    def step(self, op: Op) -> dict | None:
        """Apply one op; returns its R/MR/WAIT record, if it has one."""
        m, k, a, i = self.model, op.kind, op.args, self.index
        self.index += 1
        rec: dict | None = None
        if k == "W":
            m.write_reg(a[0], a[1])
        elif k == "R":
            val = m.read_reg(a[0])
            rec = {"k": "R", "i": i, "off": f"{a[0]:#x}", "val": f"{val:#010x}", "t": m.now}
        elif k == "MW":
            m.mem_write(a[0], a[1])
        elif k == "MF":
            m.mem_fill(a[0], a[1], a[2])
        elif k == "MR":
            data = m.mem_read(a[0], a[1])
            rec = {"k": "MR", "i": i, "addr": f"{a[0]:#x}", "len": a[1],
                   "hash": f"{fnv1a64(data):#018x}"}
            if a[1] <= 64:
                rec["hex"] = data.hex()
        elif k == "ADV":
            m.advance(a[0])
        elif k == "WAIT":
            t, lines, timed_out = m.wait(a[0], a[1])
            # CONTRACT.md: "lines" is the set of high irq lines ANDed with the WAIT mask
            rec = {"k": "WAIT", "i": i, "t": t, "lines": f"{lines & a[0]:#x}",
                   "timeout": timed_out}
        self._drain_irq()  # edges up to and including this op come before its record
        if rec is not None:
            self.records.append(rec)
        return rec


def execute(ops: list[Op], model_name: str = "spec-py",
            overrides: dict[str, int] | None = None,
            make_model: Callable[..., SpecModel] = SpecModel,
            model: SpecModel | None = None) -> list[dict]:
    """Execute every op; returns the records a runner writes, header first and `end` last."""
    wall0 = time.perf_counter()
    params = resolve_params(ops, overrides)
    if min(params.values()) < 1:
        raise ValueError(f"lat_rd and lat_wr must be >= 1 (spec 5), got {params}")
    if model is None:
        model = make_model(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
    else:
        model.lat_rd, model.lat_wr = params["lat_rd"], params["lat_wr"]
    ex = Executor(model)
    for op in ops:
        ex.step(op)
    hdr = {"k": "hdr", "model": model_name, "spec": SPEC_VERSION, "params": params}
    end = {"k": "end", "t": model.now, "wall_s": round(time.perf_counter() - wall0, 6),
           "ops": len(ops)}
    return [hdr, *ex.records, end]
