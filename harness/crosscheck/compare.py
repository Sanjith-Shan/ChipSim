"""Compare two models' result records for one vector (docs/CONTRACT.md "What the cross-check
compares").

- Exact: every R value, every MR hash, WAIT timeout flags and line levels, and each channel's
  irq edge level sequence.
- Within a tolerance (single-channel vectors only): event times of R, WAIT and irq records.
- Contended vectors: reads the sidecar marks timing-dependent are skipped, and no time is
  compared (the pair's time differences are still collected for the timing report).
- PERF_CYCLES reads are compared within the pair's tolerance expressed in cycles, since a
  register-access latency shifts START and ABORT by the same amount.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Mapping

from vectors import regs
from vectors.vecfile import Op

PERF_CYCLES_OFFS = {0x020, 0x024}

CLASSES = ("runner_error", "protocol", "reg_value", "mem", "wait", "irq_seq", "timing", "expect")


@dataclass
class Diff:
    cls: str
    i: int | None
    detail: str
    a: Any = None
    b: Any = None


@dataclass
class PairResult:
    diffs: list[Diff] = field(default_factory=list)
    time_deltas: list[int] = field(default_factory=list)  # b.t - a.t over matched timed records

    def classes(self) -> set[str]:
        return {d.cls for d in self.diffs}


def describe_op(ops: list[Op], i: int | None) -> str:
    if i is None or i >= len(ops):
        return "-"
    op = ops[i]
    text = op.format()
    if len(text) > 100:
        text = text[:97] + "..."
    if op.kind in ("R", "W"):
        text += f"   ({regs.name_of(op.args[0])})"
    return f"op {i}: {text}"


def _index(records: list[dict]) -> dict[int, dict]:
    return {r["i"]: r for r in records if "i" in r}


def _irq_by_ch(records: list[dict]) -> dict[int, list[dict]]:
    out: dict[int, list[dict]] = {}
    for r in records:
        if r["k"] == "irq":
            out.setdefault(r["ch"], []).append(r)
    return out


def compare(ops: list[Op], sidecar: Mapping[str, Any] | None, a: list[dict], b: list[dict],
            tol_ns: int, contended: bool) -> PairResult:
    """Compare model B's records against model A's."""
    res = PairResult()
    td = set((sidecar or {}).get("timing_dependent", []))
    ia, ib = _index(a), _index(b)

    def timed(i: int | None, ta: int, tb: int, what: str) -> None:
        res.time_deltas.append(tb - ta)
        if not contended and abs(tb - ta) > tol_ns:
            res.diffs.append(Diff("timing", i, f"{what}: t={ta} vs t={tb} ns "
                                  f"(|dt|={abs(tb - ta)} > tolerance {tol_ns} ns)", ta, tb))

    for i in sorted(set(ia) | set(ib)):
        ra, rb = ia.get(i), ib.get(i)
        if ra is None or rb is None or ra["k"] != rb["k"]:
            res.diffs.append(Diff("protocol", i, "record present in only one model's output",
                                  ra, rb))
            continue
        k = ra["k"]
        if k == "R":
            va, vb = int(ra["val"], 16), int(rb["val"], 16)
            off = int(ra["off"], 16)
            if contended and i in td:
                pass
            elif off in PERF_CYCLES_OFFS and tol_ns and not contended:
                if abs(va - vb) > tol_ns // 10:
                    res.diffs.append(Diff("reg_value", i, f"{regs.name_of(off)} {va} vs {vb} "
                                          f"cycles (> {tol_ns // 10} cycles)", va, vb))
            elif va != vb:
                res.diffs.append(Diff("reg_value", i, f"{regs.decode(off, va)}  vs  "
                                      f"{regs.decode(off, vb)}", va, vb))
            timed(i, ra["t"], rb["t"], f"R {regs.name_of(off)}")
        elif k == "MR":
            if ra["hash"] != rb["hash"]:
                detail = f"memory {ra['addr']}+{ra['len']}: hash {ra['hash']} vs {rb['hash']}"
                if "hex" in ra and "hex" in rb:
                    first = next(n for n in range(0, len(ra["hex"]), 2)
                                 if ra["hex"][n:n + 2] != rb["hex"][n:n + 2])
                    detail += f"; first differing byte at +{first // 2}"
                res.diffs.append(Diff("mem", i, detail, ra.get("hex"), rb.get("hex")))
        elif k == "WAIT":
            mask = ops[i].args[0] if i < len(ops) else 0xF
            la, lb = int(ra["lines"], 16) & mask, int(rb["lines"], 16) & mask
            if ra["timeout"] != rb["timeout"] or la != lb:
                res.diffs.append(Diff("wait", i, f"timeout {ra['timeout']} lines {la:#x} vs "
                                      f"timeout {rb['timeout']} lines {lb:#x}", ra, rb))
            timed(i, ra["t"], rb["t"], "WAIT return")

    qa, qb = _irq_by_ch(a), _irq_by_ch(b)
    for ch in sorted(set(qa) | set(qb)):
        ea, eb = qa.get(ch, []), qb.get(ch, [])
        la, lb = [e["level"] for e in ea], [e["level"] for e in eb]
        if la != lb:
            res.diffs.append(Diff("irq_seq", None, f"irq line {ch}: {len(la)} edges "
                                  f"{[(e['t'], e['level']) for e in ea][:8]} vs {len(lb)} edges "
                                  f"{[(e['t'], e['level']) for e in eb][:8]}", la, lb))
            continue
        for x, y in zip(ea, eb):
            timed(None, x["t"], y["t"], f"irq line {ch} edge to {x['level']}")
    return res
