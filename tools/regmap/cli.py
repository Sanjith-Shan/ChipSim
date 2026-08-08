"""Command line: python -m tools.regmap <command> (run from the repo root)."""
from __future__ import annotations

import argparse
import sys
from collections.abc import Callable
from pathlib import Path

from . import backends, markdown
from .decode import DEFAULT_TRACE_PATTERN, annotate, decode_desc, decode_reg
from .model import DEFAULT_SPEC, REPO_ROOT, Spec, SpecError, load

# Generated files kept in the repo: command -> (path, generator).
OUTPUTS: dict[str, tuple[Path, Callable[[Spec], str]]] = {
    "gen-c": (REPO_ROOT / "include" / "chipsim_dma_regs.h", backends.gen_c),
    "gen-sv": (REPO_ROOT / "include" / "chipsim_dma_pkg.sv", backends.gen_sv),
    "gen-py": (REPO_ROOT / "tools" / "regmap" / "generated" / "chipsim_dma_regs.py", backends.gen_py),
}
DEFAULT_DOC = REPO_ROOT / "docs" / "REGISTERS.md"


def _rel(path: Path) -> str:
    try:
        return str(path.relative_to(REPO_ROOT))
    except ValueError:
        return str(path)


def _write(path: Path, text: str) -> None:
    if path.exists() and path.read_text() == text:
        print(f"unchanged {_rel(path)}")
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    print(f"wrote {_rel(path)}")


def cmd_generate(spec: Spec, args: argparse.Namespace) -> int:
    targets = OUTPUTS if args.cmd == "gen-all" else {args.cmd: OUTPUTS[args.cmd]}
    for path, gen in targets.values():
        _write(path, gen(spec))
    return 0


def cmd_check(spec: Spec, args: argparse.Namespace) -> int:
    stale = [path for path, gen in OUTPUTS.values()
             if not path.exists() or path.read_text() != gen(spec)]
    for path in stale:
        print(f"STALE {_rel(path)}", file=sys.stderr)
    if stale:
        print("run: python -m tools.regmap gen-all", file=sys.stderr)
        return 1
    print(f"ok: {len(OUTPUTS)} generated files up to date")
    return 0


def cmd_gen_md(spec: Spec, args: argparse.Namespace) -> int:
    text = markdown.gen_md(spec)
    if args.output:
        _write(Path(args.output), text)
    else:
        sys.stdout.write(text)
    return 0


def cmd_check_docs(spec: Spec, args: argparse.Namespace) -> int:
    errors = markdown.check_docs(spec, Path(args.doc).read_text())
    for e in errors:
        print(f"MISMATCH {e}", file=sys.stderr)
    if errors:
        return 1
    print(f"ok: {_rel(Path(args.doc))} agrees with {_rel(spec.source)}")
    return 0


def cmd_decode(spec: Spec, args: argparse.Namespace) -> int:
    if args.desc:
        print(decode_desc(spec, args.desc))
    elif args.trace:
        for line in annotate(spec, Path(args.trace), Path(args.vec) if args.vec else None,
                             args.pattern):
            print(line)
    elif args.offset is not None and args.value is not None:
        print(decode_reg(spec, int(args.offset, 0), int(args.value, 0), write=args.write))
    else:
        print("decode: give <offset> <value>, --trace FILE or --desc HEX", file=sys.stderr)
        return 2
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="python -m tools.regmap", description=__doc__)
    p.add_argument("--spec", default=str(DEFAULT_SPEC), help="register YAML (default: %(default)s)")
    sub = p.add_subparsers(dest="cmd", required=True)
    for cmd, (path, _) in OUTPUTS.items():
        sub.add_parser(cmd, help=f"write {_rel(path)}").set_defaults(func=cmd_generate)
    sub.add_parser("gen-all", help="write every generated file").set_defaults(func=cmd_generate)
    sub.add_parser("check", help="fail if a generated file is stale").set_defaults(func=cmd_check)
    s = sub.add_parser("gen-md", help="markdown register tables (stdout or -o)")
    s.add_argument("-o", "--output")
    s.set_defaults(func=cmd_gen_md)
    s = sub.add_parser("check-docs", help="verify docs/REGISTERS.md tables against the YAML")
    s.add_argument("--doc", default=str(DEFAULT_DOC))
    s.set_defaults(func=cmd_check_docs)
    s = sub.add_parser("decode", help="decode a register value, a descriptor, or a trace")
    s.add_argument("offset", nargs="?", help="window offset or absolute virt address")
    s.add_argument("value", nargs="?")
    s.add_argument("-w", "--write", action="store_true", help="render as a write")
    s.add_argument("--desc", metavar="HEX", help="descriptor bytes in memory order (64 hex chars)")
    s.add_argument("--trace", metavar="FILE", help="JSON-lines result file or text trace")
    s.add_argument("--vec", metavar="FILE", help="the .vec the results came from (shows W ops)")
    s.add_argument("--pattern", default=DEFAULT_TRACE_PATTERN,
                   help="regex for text traces: groups (op, off, val) or named op/off/val "
                        "(default: %(default)s)")
    s.set_defaults(func=cmd_decode)
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        spec = load(args.spec)
        return args.func(spec, args)
    except (SpecError, ValueError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
