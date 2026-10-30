"""Timing class of a vector: does it START inside a leftover-burst window (spec 5.2)?

After an ABORT or SOFT_RESET, a burst already on the bus holds it to its last beat. A START
issued inside that window begins its first fetch late in the models that model bus contention
(rtl, sc-at) and on time in the reference-timing models (spec-py, qemu, sc-lt). Such a vector
keeps exact data checks everywhere, but its times, and any read whose value depends on how
far the restarted chain has got, are compared exactly only within the reference-timing group.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from vectors.execute import Executor, resolve_params
from vectors.specmodel import SpecModel
from vectors.vecfile import Op

PERF_CYCLES_OFFS = (0x020, 0x024)


@dataclass
class TimingClass:
    leftover_restarts: list[int] = field(default_factory=list)  # op indices of such STARTs
    timing_dependent: list[int] = field(default_factory=list)   # R ops affected by the delay

    @property
    def name(self) -> str:
        return "leftover" if self.leftover_restarts else "exact"


def classify(ops: list[Op]) -> TimingClass:
    """Replay on the spec model and find STARTs inside a leftover window, plus the reads that
    depend on their delay: PERF_CYCLES from then on, and any read made while such a restarted
    chain is still running (after its START instant)."""
    params = resolve_params(ops)
    model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
    ex = Executor(model)
    tc = TimingClass()
    delayed: dict[int, int] = {}  # channel -> START instant of its delayed run
    for i, op in enumerate(ops):
        model.read_reg(0)  # bring the model to `now`
        for ch in [c for c in delayed if not model.ch[c].busy]:
            del delayed[ch]
        if op.kind == "R" and tc.leftover_restarts and (
                op.args[0] in PERF_CYCLES_OFFS
                or any(model.now > t0 for t0 in delayed.values())):
            tc.timing_dependent.append(i)
        before = [(c.busy, c.start_t) for c in model.ch]
        ex.step(op)
        if op.kind != "W":
            continue
        for c, (was_busy, was_start) in zip(model.ch, before):
            started_now = c.busy and c.start_t == model.now and (not was_busy or was_start != model.now)
            if started_now and model.leftover_until > model.now:
                tc.leftover_restarts.append(i)
                delayed[c.index] = model.now
    return tc


def engine_active(model: SpecModel) -> bool:
    """CONTRACT.md time model: the engine is idle only when no channel is BUSY *and* no burst
    is in flight, so a leftover burst draining after an abort or reset (5.2) counts as active.
    Runners without zero-time register access pay a cycle per write while active."""
    return bool(model.busy_mask()) or model.leftover_window_open()


def active_write_runs(ops: list[Op]) -> list[tuple[int, int]]:
    """(op index, writes so far this time step) for every register write that costs a model
    without zero-time register access (the RTL) an extra cycle: a write issued while the engine
    is active after another write that was issued while, or left, the engine active since the
    last ADV/WAIT (e.g. START, then SOFT_RESET, then W1C at one instant: the W1C is late by
    two cycles). Vectors outside the contended profile must have none."""
    params = resolve_params(ops)
    model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
    ex = Executor(model)
    out: list[tuple[int, int]] = []
    run = 0
    for i, op in enumerate(ops):
        model.read_reg(0)
        if op.kind in ("ADV", "WAIT"):
            run = 0
            ex.step(op)
            continue
        before = engine_active(model)
        ex.step(op)
        if op.kind == "W" and (before or engine_active(model)):
            run += 1
            if before and run > 1:
                out.append((i, run))
    return out
