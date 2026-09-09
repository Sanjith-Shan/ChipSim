"""Runner for the executable spec model, with the contract runner CLI (docs/CONTRACT.md).

    python -m vectors.specmodel_runner --vec in.vec --out out.jsonl [--param lat_rd=3 ...]

Exit 0 when the vector ran to END; non-zero on a malformed vector. Model name: `spec-py`.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Callable, Sequence

from vectors.execute import execute
from vectors.specmodel import SpecModel
from vectors.vecfile import PARAM_NAMES, VecError, load


def parse_param(text: str) -> tuple[str, int]:
    name, _, value = text.partition("=")
    if name not in PARAM_NAMES or not value:
        raise argparse.ArgumentTypeError(f"expected name=value with name in {PARAM_NAMES}")
    return name, int(value, 0)


def main(argv: Sequence[str] | None = None, model_name: str = "spec-py",
         make_model: Callable[..., SpecModel] = SpecModel) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--vec", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--param", action="append", default=[], type=parse_param)
    args = ap.parse_args(argv)
    try:
        ops = load(args.vec)
    except (OSError, VecError) as exc:
        print(f"{model_name}: {exc}", file=sys.stderr)
        return 2
    try:
        records = execute(ops, model_name, dict(args.param), make_model)
    except ValueError as exc:  # e.g. lat_rd = 0
        print(f"{model_name}: {exc}", file=sys.stderr)
        return 2
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("w") as f:
        for rec in records:
            f.write(json.dumps(rec, separators=(",", ":")) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
