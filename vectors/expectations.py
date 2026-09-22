"""Check a runner's result records against a vector's expectation sidecar."""

from __future__ import annotations

from typing import Any, Mapping

from vectors import regs
from vectors.vecfile import Op

CLK_NS = 10
PERF_CYCLES_LO = 0x020
Problem = tuple[int | None, str]  # (op index or None, message)


def records_by_index(records: list[dict]) -> dict[int, dict]:
    return {r["i"]: r for r in records if "i" in r}


def _check_op(i: int, op: Op | None, exp: Mapping[str, Any], rec: dict | None,
              time_tol_ns: int | None) -> list[str]:
    where = f"op {i} ({op.format() if op else '?'})"
    if rec is None or rec["k"] != exp["k"]:
        return [f"{where}: no {exp['k']} record"]
    out: list[str] = []
    if exp["k"] == "R":
        got, want, mask = int(rec["val"], 16), int(exp["val"], 16), int(exp["mask"], 16)
        off = int(rec["off"], 16)
        if off == PERF_CYCLES_LO and time_tol_ns:
            # a model with register-access latency shifts START/ABORT by up to its tolerance
            if abs(got - want) > time_tol_ns // CLK_NS:
                out.append(f"{where}: PERF_CYCLES_LO {got}, expected {want} "
                           f"(tolerance {time_tol_ns // CLK_NS} cycles)")
        elif got & mask != want & mask:
            out.append(f"{where}: got {regs.decode(off, got)}, expected "
                       f"{regs.decode(off, want)} under mask {mask:#010x}")
    elif exp["k"] == "MR":
        if rec["hash"] != exp["hash"]:
            detail = f" got {rec.get('hex')} expected {exp.get('hex')}" if "hex" in exp else ""
            out.append(f"{where}: memory hash {rec['hash']} != {exp['hash']}{detail}")
    elif exp["k"] == "WAIT":
        if "timeout" in exp and rec["timeout"] != exp["timeout"]:
            out.append(f"{where}: timeout={rec['timeout']}, expected {exp['timeout']}")
        if "t" in exp and time_tol_ns is not None and abs(rec["t"] - exp["t"]) > time_tol_ns:
            out.append(f"{where}: returned at t={rec['t']} ns, expected {exp['t']} ns "
                       f"(tolerance {time_tol_ns} ns)")
        if "lines" in exp and op is not None:
            m = op.args[0]
            if int(rec["lines"], 16) & m != int(exp["lines"], 16) & m:
                out.append(f"{where}: lines {rec['lines']}, expected {exp['lines']}")
    return out


def check_records_at(ops: list[Op], sidecar: Mapping[str, Any], records: list[dict],
                     time_tol_ns: int | None = 0,
                     skip_timing_dependent: bool = False) -> list[Problem]:
    """Every unmet expectation, with the op index it belongs to.

    `time_tol_ns=None` skips expected times entirely and `skip_timing_dependent` skips the
    reads the sidecar marks timing-dependent (contended vectors, and leftover-burst vectors on
    models that model contention)."""
    skip = set(sidecar.get("timing_dependent", [])) if skip_timing_dependent else set()
    problems: list[Problem] = []
    if not records or records[-1].get("k") != "end":
        problems.append((None, "result has no `end` record (runner did not reach END)"))
    by_i = records_by_index(records)
    for key, exp in sidecar.get("expect", {}).items():
        i = int(key)
        if i in skip:
            continue
        op = ops[i] if i < len(ops) else None
        problems += [(i, msg) for msg in _check_op(i, op, exp, by_i.get(i), time_tol_ns)]
    for ch, want in sidecar.get("irq", {}).items():
        got = [[r["t"], r["level"]] for r in records if r["k"] == "irq" and r["ch"] == int(ch)]
        levels_ok = [lv for _, lv in got] == [lv for _, lv in want]
        times_ok = time_tol_ns is None or (levels_ok and all(
            abs(g[0] - w[0]) <= time_tol_ns for g, w in zip(got, want)))
        if not (levels_ok and times_ok):
            problems.append((None, f"irq line {ch}: edges [t, level] {got}, expected {want}"))
    return problems


def check_records(ops: list[Op], sidecar: Mapping[str, Any], records: list[dict],
                  time_tol_ns: int | None = 0) -> list[str]:
    """One human-readable line per unmet expectation (empty list: all met)."""
    return [msg for _, msg in check_records_at(ops, sidecar, records, time_tol_ns)]


def spec_check(ops: list[Op], sidecar: Mapping[str, Any] | None = None) -> list[str]:
    """Run a vector on the spec model and enforce the vector rules (CONTRACT.md, spec 4.3,
    4.5, 5): latencies >= 1, times on the 10 ns grid, no MR over bytes left undefined by an
    abort or reset, ends idle. With a sidecar, also every expectation exactly."""
    from vectors.execute import Executor, resolve_params
    from vectors.specmodel import SpecModel

    problems = [f"op {i} ({op.format()}): time {op.args[-1]} ns is not a multiple of {CLK_NS} ns"
                for i, op in enumerate(ops)
                if op.kind in ("ADV", "WAIT") and op.args[-1] % CLK_NS]
    params = resolve_params(ops)
    try:
        model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
    except ValueError as exc:
        return problems + [str(exc)]
    ex = Executor(model)
    for i, op in enumerate(ops):
        if op.kind == "MR":
            model.read_reg(0)  # bring the model up to `now`
            bad = model.undefined_overlap(op.args[0], op.args[1])
            if bad:
                ranges = ", ".join(f"{a:#x}..{b:#x}" for a, b in bad)
                problems.append(f"op {i} ({op.format()}): reads bytes left undefined by an "
                                f"abort/reset of an in-flight chunk ({ranges}); spec 4.3")
        ex.step(op)
    if model.busy_mask():
        problems.append(f"vector does not end idle: busy channels mask {model.busy_mask():#x}")
    if sidecar is not None:
        records = [{"k": "hdr"}, *ex.records, {"k": "end", "t": model.now}]
        problems += check_records(ops, sidecar, records)
    return problems
