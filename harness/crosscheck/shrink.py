"""Vector shrinker: delta-debug a diverging vector down to a minimal repro.

    python -m harness.crosscheck.shrink in.vec --models spec-py,rtl [--out min.vec]
        [--runner name='cmd'] [--tol a:b=ns]

1. Runs the two models on the vector and records which divergence classes it shows.
2. ddmin over the ops: removes chunks of ops while the vector stays valid (spec model: ends
   idle, no MR while a channel is busy, at most one channel busy at any mid-flight R) and
   still shows at least one of the original divergence classes.
3. Shrinks numbers where that is easy: ADV times, MF/MR lengths, WAIT timeouts and the `len`
   field of 32-byte descriptor writes, by bisection.

Every candidate is run on both models through their runners, so this works on any model pair.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import tempfile
from pathlib import Path
from typing import Callable, Sequence

from harness.crosscheck.compare import compare
from harness.crosscheck.models import Tolerances
from harness.crosscheck.run import run_model
from vectors.execute import Executor, resolve_params
from vectors.expectations import spec_check
from vectors.timing_class import active_write_runs
from vectors import regs
from vectors.specmodel import Descriptor, SpecModel
from vectors.vecfile import END, Op, format_ops, load

Predicate = Callable[[list[Op]], bool]


def valid(ops: list[Op]) -> bool:
    """A shrunk vector must still be one the spec defines: the compiler's vector rules
    (spec_check: grid, latencies, no MR over undefined bytes, ends idle), P lines first, no
    MR while a channel is busy and no R while two are (spec 4.5)."""
    if not ops or ops[-1].kind != "END" or any(op.kind == "END" for op in ops[:-1]):
        return False
    seen_other = False
    for op in ops:
        if op.kind == "P" and seen_other:
            return False
        seen_other |= op.kind != "P"
    if spec_check(ops) or active_write_runs(ops):
        # also no second register write in one time step while the engine is active: such
        # a repro would only show the RTL's register-access cost (CONTRACT time model)
        return False
    params = resolve_params(ops)
    model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
    ex = Executor(model)
    for op in ops:
        model.read_reg(0)  # bring the model to `now` before judging this op
        busy = bin(model.busy_mask()).count("1")
        if (op.kind == "MR" and busy) or (op.kind == "R" and busy > 1):
            return False
        ex.step(op)
    return True


class Oracle:
    """Runs both models on candidate vectors (cached) and reports their divergence classes."""

    def __init__(self, models: tuple[str, str], workdir: Path,
                 overrides: dict[str, str] | None = None, tol: Tolerances | None = None) -> None:
        self.models, self.workdir = models, workdir
        self.overrides, self.tol = overrides or {}, tol or Tolerances()
        self.cache: dict[str, set[str]] = {}
        self.runs = 0

    def classes(self, ops: list[Op]) -> set[str]:
        text = format_ops(ops)
        key = hashlib.sha1(text.encode()).hexdigest()
        if key in self.cache:
            return self.cache[key]
        vec = self.workdir / f"{key}.vec"
        vec.write_text(text)
        a, b = (run_model(m, vec, self.workdir / f"{key}.{m}.jsonl", self.overrides)
                for m in self.models)
        self.runs += 1
        if not (a.ok and b.ok):
            result = {"runner_error"}
        else:
            result = compare(ops, None, a.records, b.records,
                             self.tol.ns(*self.models), contended=False).classes()
        self.cache[key] = result
        return result


def ddmin(items: list[Op], test: Predicate) -> list[Op]:
    """Zeller's ddmin on the complement side: drop chunks while `test` holds."""
    n = 2
    while len(items) >= 2:
        size = -(-len(items) // n)
        for start in range(0, len(items), size):
            candidate = items[:start] + items[start + size:]
            if candidate and test(candidate):
                items, n = candidate, max(n - 1, 2)
                break
        else:
            if n >= len(items):
                break
            n = min(len(items), 2 * n)
    return items


def shrink_numbers(ops: list[Op], test: Predicate) -> list[Op]:
    """Bisect numeric operands towards small values while the divergence remains."""
    ops = list(ops)

    def try_smaller(i: int, make: Callable[[int], Op], current: int, floor: int, step: int) -> None:
        def works(v: int) -> bool:
            return test(ops[:i] + [make(v)] + ops[i + 1:])

        # Divergence is rarely monotone in a number (an abort time can fall in a harmless
        # window), so probe floor, step, 2*step, 4*step ... first, then bisect below the hit.
        lo, hi, v = floor, current, max(floor, 0)
        while v < current:
            if works(v):
                hi = v
                break
            lo, v = v, max(step, v * 2)
        while hi - lo > step:  # invariant: `hi` works, `lo` was the last probe that failed
            mid = (lo + hi) // 2 // step * step
            if mid <= lo:
                break
            if works(mid):
                hi = mid
            else:
                lo = mid
        if hi != current:
            ops[i] = make(hi)

    for i in range(len(ops)):
        op = ops[i]
        if op.kind == "ADV":
            try_smaller(i, lambda v: op.with_args(v), op.args[0], 0, 10)
        elif op.kind == "WAIT":
            try_smaller(i, lambda v: op.with_args(op.args[0], v), op.args[1], 0, 10)
        elif op.kind in ("MF", "MR"):
            try_smaller(i, lambda v: op.with_args(op.args[0], v, *op.args[2:]), op.args[1], 1, 1)
        elif op.kind == "MW" and len(op.args[1]) % 32 == 0 and op.args[0] % 32 == 0:
            for slot in range(0, len(op.args[1]), 32):  # each descriptor's len field
                cur = ops[i]
                length = struct.unpack_from("<I", cur.args[1], slot + 16)[0]

                def with_len(v: int, cur: Op = cur, slot: int = slot) -> Op:
                    b = bytearray(cur.args[1])
                    struct.pack_into("<I", b, slot + 16, v)
                    return cur.with_args(cur.args[0], bytes(b))
                if length > 1:
                    try_smaller(i, with_len, length, 1, 1)
    return ops


def annotate(op: Op) -> Op:
    """Fresh comments for a shrunk vector (the original ones may no longer be true)."""
    if op.kind == "W":
        return Op(op.kind, op.args, regs.decode(op.args[0], op.args[1]))
    if op.kind == "R":
        return Op(op.kind, op.args, regs.name_of(op.args[0]))
    if op.kind == "MW" and len(op.args[1]) % 32 == 0 and op.args[0] % 32 == 0:
        descs = [Descriptor.unpack(op.args[1][j:j + 32]) for j in range(0, len(op.args[1]), 32)]
        text = "; ".join(f"desc src={d.src:#x} dst={d.dst:#x} len={d.len} flags={d.flags:#x} "
                         f"next={d.next:#x}" for d in descs[:4])
        return Op(op.kind, op.args, text + (" ..." if len(descs) > 4 else ""))
    return Op(op.kind, op.args)


def shrink(ops: list[Op], oracle: Oracle, log: Callable[[str], None] = print) -> tuple[list[Op], set[str]]:
    target = oracle.classes(ops)
    if not target:
        raise ValueError("the models do not diverge on this vector")
    log(f"original: {len(ops)} ops, divergence classes {sorted(target)}")

    def test(candidate: list[Op]) -> bool:
        return valid(candidate) and bool(oracle.classes(candidate) & target)

    body = ddmin(ops[:-1], lambda c: test(c + [END()]))
    # one-at-a-time pass catches what the chunked passes left
    i = 0
    while i < len(body):
        cand = body[:i] + body[i + 1:]
        if test(cand + [END()]):
            body = cand
        else:
            i += 1
    out = shrink_numbers(body + [END()], test)
    log(f"shrunk:   {len(out)} ops after {oracle.runs} model-pair runs")
    return out, oracle.classes(out)


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("vec", type=Path)
    ap.add_argument("--models", required=True, help="exactly two models, e.g. spec-py,rtl")
    ap.add_argument("--out", type=Path, help="default: <vec stem>.min.vec next to the input")
    ap.add_argument("--runner", action="append", default=[], help="name='command line'")
    ap.add_argument("--tol", action="append", default=[], help="a:b=ns or a=ns")
    args = ap.parse_args(argv)
    models = tuple(m.strip() for m in args.models.split(","))
    if len(models) != 2:
        ap.error("--models takes exactly two models")
    overrides = dict(r.split("=", 1) for r in args.runner)
    tol = Tolerances({k: int(v) for k, v in (t.split("=", 1) for t in args.tol)})
    ops = load(args.vec)
    with tempfile.TemporaryDirectory(prefix="chipsim-shrink-") as tmp:
        oracle = Oracle((models[0], models[1]), Path(tmp), overrides, tol)
        try:
            small, classes = shrink(ops, oracle)
        except ValueError as exc:
            print(f"{args.vec}: {exc}", file=sys.stderr)
            return 2
    out = args.out or args.vec.with_name(args.vec.stem + ".min.vec")
    header = (f"minimised from {args.vec.name} ({len(ops)} ops -> {len(small)} ops)\n"
              f"diverges between {models[0]} and {models[1]}: {', '.join(sorted(classes))}\n"
              f"GENERATED by python -m harness.crosscheck.shrink")
    out.write_text(format_ops([annotate(op) for op in small], header))
    print(out.read_text(), end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
