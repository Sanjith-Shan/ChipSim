"""Functional coverage: bins filled by replaying vectors on the spec model.

    python -m vectors.coverage build/vectors/directed build/vectors/random [--json out.json]

Every bin is defined up front, so "closed" means every bin was hit at least once. Bins marked
directed-only (exact-instant corner cases the random generator deliberately stays away from,
see spec 4.4 and the generator's margin) are reported but not required by `--until-covered`.
"""

from __future__ import annotations

import argparse
import json
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Sequence

from vectors.execute import Executor, resolve_params
from vectors.specmodel import BUS_BYTES, NUM_CH, PAGE, Err, SpecModel
from vectors.vecfile import Op, load


def _bins() -> dict[str, list[str]]:
    errs = [e.name for e in Err if e is not Err.NONE]
    return {
        "error_x_channel": [f"{e}@ch{c}" for e in errs for c in range(NUM_CH)],
        "burst": [str(b) for b in range(8)],
        "chunk_limit": ["burst", "rem", "src_page", "dst_page", "both_pages", "partial_beat"],
        "chain_len": ["1", "2-4", "5-16", "17-255", "256"],
        "abort_phase": ["fetch", "decode", "read", "write", "on_boundary", "idle_ignored"],
        "concurrency": ["1", "2", "3", "4"],
        "w1c": ["none_pending", "partial", "all_pending", "DONE", "DESC", "ERR", "set_wins"],
        "irq_mask": ["none", "all", "done_only", "desc_only", "err_only", "mixed"],
        "irq_line": ["rise_done", "rise_desc", "rise_err", "rise_on_mask_write", "fall_on_w1c",
                     "fall_on_mask_write", "fall_on_reset"],
        "desc_irq": ["none", "flag", "all", "flag_and_all", "desc_and_done_same_instant"],
        "start_ignored": ["disabled", "busy", "abort_and_start"],
        "misc": ["desc_ptr_ignored", "soft_reset_busy", "soft_reset_idle", "overlap_forward",
                 "overlap_backward", "lat_nondefault", "addr_above_40", "leftover_restart"],
    }


BINS = _bins()
DIRECTED_ONLY = {("abort_phase", "on_boundary"), ("start_ignored", "abort_and_start"),
                 ("w1c", "set_wins")}


def chain_bucket(n: int) -> str:
    if n == 1:
        return "1"
    if n <= 4:
        return "2-4"
    if n <= 16:
        return "5-16"
    if n <= 255:
        return "17-255"
    return "256"


def chunk_limit(s: int, d: int, n: int, rem: int, burst: int) -> str:
    """Which term of n = min(B, rem, 4096 - s%4096, 4096 - d%4096) cut this chunk short."""
    b = BUS_BYTES << min(burst, 4)
    src_cut, dst_cut = PAGE - s % PAGE == n, PAGE - d % PAGE == n
    if n < b and n < rem:
        if src_cut and dst_cut:
            return "both_pages"
        return "src_page" if src_cut else "dst_page"
    return "rem" if rem == n and rem < b else "burst"


def mask_class(mask: int) -> str:
    groups = [mask & 0xF, mask >> 8 & 0xF, mask >> 16 & 0xF]
    if mask == 0:
        return "none"
    if mask == 0x000F0F0F:
        return "all"
    nonzero = [i for i, g in enumerate(groups) if g]
    if len(nonzero) == 1:
        return ["done_only", "desc_only", "err_only"][nonzero[0]]
    return "mixed"


@dataclass
class Coverage:
    hits: dict[str, Counter] = field(default_factory=lambda: {g: Counter() for g in BINS})
    vectors: int = 0

    def hit(self, group: str, name: str) -> None:
        if name not in BINS[group]:
            raise KeyError(f"no bin {group}/{name}")
        self.hits[group][name] += 1

    # ---- replay ----
    def add_vector(self, ops: Sequence[Op]) -> None:
        params = resolve_params(ops)
        if params != {"lat_rd": 2, "lat_wr": 2}:
            self.hit("misc", "lat_nondefault")
        model = SpecModel(lat_rd=params["lat_rd"], lat_wr=params["lat_wr"])
        obs = _Observer(self, model)
        model.observer = obs
        ex = Executor(model)
        for op in ops:
            obs.before_op(op)
            ex.step(op)
            obs.after_op(op)
        self.vectors += 1

    # ---- reporting ----
    def missing(self, include_directed_only: bool = False) -> list[tuple[str, str]]:
        return [(g, b) for g, names in BINS.items() for b in names
                if not self.hits[g][b]
                and (include_directed_only or (g, b) not in DIRECTED_ONLY)]

    def summary(self) -> dict:
        total = sum(len(v) for v in BINS.values())
        hit = sum(1 for g, names in BINS.items() for b in names if self.hits[g][b])
        groups = {g: {b: self.hits[g][b] for b in names} for g, names in BINS.items()}
        return {"vectors": self.vectors, "bins": total, "hit": hit,
                "percent": round(100.0 * hit / total, 1),
                "missing": [f"{g}/{b}" for g, b in self.missing(True)],
                "missing_random_closable": [f"{g}/{b}" for g, b in self.missing(False)],
                "groups": groups}

    def table(self) -> str:
        lines = [f"{'group':<16} {'hit':>7}  missing"]
        for g, names in BINS.items():
            hit = sum(1 for b in names if self.hits[g][b])
            miss = [b for b in names if not self.hits[g][b]]
            lines.append(f"{g:<16} {hit:>3}/{len(names):<3}  {', '.join(miss) or '-'}")
        s = self.summary()
        lines.append(f"TOTAL {s['hit']}/{s['bins']} bins ({s['percent']}%) over {s['vectors']} vectors")
        return "\n".join(lines)


class _Observer:
    """Turns spec-model events into bin hits."""

    def __init__(self, cov: Coverage, model: SpecModel) -> None:
        self.cov, self.model = cov, model
        self.last_chunk_t: dict[int, int] = {}
        self.lines_before = 0
        self.op: Op | None = None

    def before_op(self, op: Op) -> None:
        self.op = op
        self.model.read_reg(0)  # bring the model up to `now` so line changes belong to this op
        self.lines_before = self.model.lines()
        if op.kind == "W" and op.args[0] == 0x10:
            pending = self.model.irq_status
            val = op.args[1] & 0x000F0F0F
            if val & pending == 0:
                self.cov.hit("w1c", "none_pending")
            elif pending & ~val:
                self.cov.hit("w1c", "partial")
            else:
                self.cov.hit("w1c", "all_pending")
            for name, sh in (("DONE", 0), ("DESC", 8), ("ERR", 16)):
                if val & pending & (0xF << sh):
                    self.cov.hit("w1c", name)
            now = self.model.now
            if any(val & bit and t == now for bit, t in self.model.irq_set_t.items()):
                self.cov.hit("w1c", "set_wins")

    def after_op(self, op: Op) -> None:
        if op.kind != "W":
            return
        after = self.model.lines()
        rose, fell = after & ~self.lines_before, self.lines_before & ~after
        off = op.args[0]
        if rose and off == 0x14:
            self.cov.hit("irq_line", "rise_on_mask_write")
        if fell and off == 0x14:
            self.cov.hit("irq_line", "fall_on_mask_write")
        if fell and off == 0x10:
            self.cov.hit("irq_line", "fall_on_w1c")
        if fell and off == 0x0C:
            self.cov.hit("irq_line", "fall_on_reset")

    def __call__(self, kind: str, t: int, ch: int | None, info: dict) -> None:
        cov, m = self.cov, self.model
        if kind == "start":
            cov.hit("concurrency", str(bin(m.busy_mask()).count("1")))
            if m.leftover_until > t:
                cov.hit("misc", "leftover_restart")
        elif kind == "fetch":
            cov.hit("burst", str(info["burst"]))
        elif kind == "desc":
            s, d, n = info["src"], info["dst"], info["len"]
            if s < d < s + n:
                cov.hit("misc", "overlap_forward")
            elif d < s < d + n:
                cov.hit("misc", "overlap_backward")
            if max(s, d) >= 1 << 40:
                cov.hit("misc", "addr_above_40")
        elif kind == "chunk":
            cov.hit("chunk_limit", chunk_limit(info["s"], info["d"], info["n"], info["rem"],
                                               info["burst"]))
            n = info["n"]
            if n % BUS_BYTES:
                cov.hit("chunk_limit", "partial_beat")
        elif kind == "chunk_done":
            assert ch is not None
            self.last_chunk_t[ch] = t
        elif kind == "desc_done":
            flag, all_ = info["irq_flag"], info["irq_all"]
            cov.hit("desc_irq", {(False, False): "none", (True, False): "flag",
                                 (False, True): "all", (True, True): "flag_and_all"}[(flag, all_)])
            if ch is not None and (flag or all_) and m.irq_mask & (1 << (8 + ch)):
                cov.hit("irq_line", "rise_desc")
        elif kind == "done":
            cov.hit("chain_len", chain_bucket(info["count"]))
            if info["desc_irq"]:
                cov.hit("desc_irq", "desc_and_done_same_instant")
            if ch is not None and m.irq_mask & (1 << ch):
                cov.hit("irq_line", "rise_done")
        elif kind == "error":
            assert ch is not None
            cov.hit("error_x_channel", f"{Err(info['code']).name}@ch{ch}")
            if m.irq_mask & (1 << (16 + ch)):
                cov.hit("irq_line", "rise_err")
        elif kind == "abort":
            assert ch is not None
            if self.last_chunk_t.get(ch) == t or info["phase"] == "fetch" and \
                    self._fetch_began_now(ch, t):
                cov.hit("abort_phase", "on_boundary")
            else:
                cov.hit("abort_phase", info["phase"])
            if self.op is not None and self.op.args[1] & 0x2 and m.ch[ch].ctrl & 1:
                cov.hit("start_ignored", "abort_and_start")
        elif kind == "abort_ignored":
            cov.hit("abort_phase", "idle_ignored")
        elif kind == "start_ignored":
            cov.hit("start_ignored", info["reason"])
        elif kind == "desc_ptr_ignored":
            cov.hit("misc", "desc_ptr_ignored")
        elif kind == "soft_reset":
            cov.hit("misc", "soft_reset_busy" if info["busy_mask"] else "soft_reset_idle")
        elif kind == "mask":
            cov.hit("irq_mask", mask_class(info["val"]))

    def _fetch_began_now(self, ch: int, t: int) -> bool:
        c = self.model.ch[ch]
        return c.event_t is not None and c.event_t - (self.model.lat_rd + 4) * 10 == t


def vec_files(paths: Iterable[Path]) -> list[Path]:
    out: list[Path] = []
    for p in paths:
        out += sorted(p.glob("*.vec")) if p.is_dir() else [p]
    return out


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Functional coverage of .vec files on the spec model")
    ap.add_argument("paths", nargs="+", type=Path, help=".vec files or directories of them")
    ap.add_argument("--json", type=Path, help="write the full coverage summary here")
    args = ap.parse_args(argv)
    cov = Coverage()
    for f in vec_files(args.paths):
        cov.add_vector(load(f))
    print(cov.table())
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(cov.summary(), indent=1) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
