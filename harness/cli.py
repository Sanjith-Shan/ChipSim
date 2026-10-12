"""Command line: python -m harness {build,run,ladder,inject,report,stages}."""

from __future__ import annotations

import argparse
import datetime as dt
import json
import signal
import sys
import time
from pathlib import Path

from harness import build as buildmod
from harness import inject as injectmod
from harness.common import new_run_dir, rel
from harness.ladder import climb, first_failure, select
from harness.result import Context
from harness.stages import LADDER, STAGE_DOC, STAGES, STEP_LABEL
from harness.summary import build_summary, report, table, write_summary


def _context(args: argparse.Namespace, run_dir: Path) -> Context:
    ctx = Context(run_dir=run_dir, trace=args.trace, jobs=args.jobs, random=args.random,
                  seed=args.seed, timeout_scale=args.timeout_scale)
    if args.qemu:
        ctx.qemu = Path(args.qemu).resolve()
    for g in args.qemu_global:
        ctx.qemu_args += ["-global", g]
    return ctx


def _climb(suite: str, names: list[str], args: argparse.Namespace) -> int:
    run_dir = new_run_dir(suite)
    ctx = _context(args, run_dir)
    started = dt.datetime.now(dt.timezone.utc)
    t0 = time.monotonic()
    results = climb(STAGES, names, ctx, keep_going=args.keep_going)
    summary = build_summary(suite, run_dir, results, started, time.monotonic() - t0, context={
        "stages": names, "qemu": rel(ctx.qemu), "qemu_args": ctx.qemu_args, "trace": ctx.trace,
        "random": ctx.random, "seed": ctx.seed, "keep_going": args.keep_going})
    path = write_summary(run_dir, summary)
    print()
    print(table(results, STEP_LABEL))
    print()
    bad = first_failure(results)
    if bad:
        print(f"FAILED at stage {bad.stage} ({bad.status}): {bad.reason}")
        if bad.triage:
            print(f"triage: {bad.triage}")
        print(f"logs:   {rel(run_dir / bad.stage)}")
    else:
        print(f"PASS: {len(results)} stage(s) in {summary['duration_s']:.1f} s")
    print(f"summary: {rel(path)}")
    return 0 if bad is None else 1


def cmd_build(args: argparse.Namespace) -> int:
    names = args.components or list(buildmod.COMPONENTS)
    unknown = [n for n in names if n not in buildmod.COMPONENTS]
    if unknown:
        print(f"harness: unknown component(s) {unknown}; known: {', '.join(buildmod.COMPONENTS)}",
              file=sys.stderr)
        return 2
    if args.plan:
        for c, h, stale, why in buildmod.plan(names):
            print(f"{c.name:<10} {'STALE' if stale else 'ok':<6} {h[:12]}  {why}")
        return 0
    run_dir = new_run_dir("build")
    t0 = time.monotonic()
    results = buildmod.build(names, run_dir, force=args.force, keep_going=args.keep_going)
    data = {"suite": "build", "duration_s": round(time.monotonic() - t0, 1),
            "components": [r.__dict__ for r in results]}
    (run_dir / "build.json").write_text(json.dumps(data, indent=2) + "\n")
    for r in results:
        print(f"{r.name:<10} {r.status:<11} {r.duration_s:8.1f}s  {r.reason or r.log}")
    print(f"build log dir: {rel(run_dir)}")
    return 0 if all(r.status in ("built", "up-to-date") for r in results) else 1


def cmd_run(args: argparse.Namespace) -> int:
    return _climb(args.stage, [args.stage], args)


def cmd_ladder(args: argparse.Namespace) -> int:
    try:
        names = select(LADDER, args.from_, args.to)
    except ValueError as e:
        print(f"harness: {e}", file=sys.stderr)
        return 2
    names = [n for n in names if n not in args.skip]
    return _climb("ladder", names, args)


def cmd_inject(args: argparse.Namespace) -> int:
    table_s = injectmod.scenarios()
    if args.list or (not args.scenario and not args.all and not args.check):
        for s in table_s.values():
            print(f"{s.name:<28} {s.kind:<9} {s.title}\n{'':<38}expect: {s.expect}")
        return 0
    if args.check:
        checks = injectmod.check_patches()
        for name, ok, msg in checks:
            print(f"{name:<40} {'applies' if ok else 'DOES NOT APPLY: ' + msg}")
        return 0 if all(ok for _, ok, _ in checks) else 1
    if args.all:
        names = [n for n, s in table_s.items() if s.kind == "mutation"] + \
            [n for n, s in table_s.items() if s.kind == "fault"]
    else:
        names = args.scenario
    inject_dir, rows = injectmod.run_inject(names, keep_going=args.keep_going,
                                            trace=not args.no_trace, random=args.random,
                                            seed=args.seed, jobs=args.jobs)
    print()
    print(injectmod.inject_table(rows))
    print(f"results: {rel(inject_dir)}/inject.json, inject.md")
    return 0


def cmd_report(args: argparse.Namespace) -> int:
    sys.stdout.write(report([Path(p) for p in args.paths], aggregate_only=args.aggregate))
    return 0


def cmd_stages(_: argparse.Namespace) -> int:
    for n in LADDER:
        print(f"{STEP_LABEL[n]:>3}  {n:<11} {STAGE_DOC[n]}")
    return 0


def _run_opts(p: argparse.ArgumentParser) -> None:
    p.add_argument("--qemu", help="QEMU binary (default $CHIPSIM_WORK/out/qemu/bin/...)")
    p.add_argument("--global", dest="qemu_global", action="append", default=[], metavar="DRV.PROP=V",
                   help="QEMU -global for guest stages, e.g. chipsim-dma.fault-kind=src")
    p.add_argument("--trace", action="store_true", help="log chipsim_dma_* trace events")
    p.add_argument("--keep-going", action="store_true", help="run every stage even after a failure")
    p.add_argument("--random", type=int, default=0, help="crosscheck: N extra random vectors")
    p.add_argument("--seed", type=int, default=1, help="crosscheck: random generator seed")
    p.add_argument("-j", "--jobs", type=int, default=3)
    p.add_argument("--timeout-scale", type=float, default=1.0,
                   help="multiply every stage timeout (slow or loaded hosts)")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m harness",
                                 description="ChipSim harness: build, boot, test, report.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("build", help="run scripts/build_*.sh that are stale, in dependency order")
    p.add_argument("components", nargs="*", metavar="component",
                   help=f"default all: {', '.join(buildmod.COMPONENTS)}")
    p.add_argument("--force", action="store_true")
    p.add_argument("--plan", action="store_true", help="show what is stale and why; build nothing")
    p.add_argument("--keep-going", action="store_true")
    p.set_defaults(fn=cmd_build)

    p = sub.add_parser("run", help="run one stage or suite")
    p.add_argument("stage", choices=LADDER)
    _run_opts(p)
    p.set_defaults(fn=cmd_run)

    p = sub.add_parser("ladder", help="climb the bring-up ladder, stop at the first failure")
    p.add_argument("--from", dest="from_", choices=LADDER)
    p.add_argument("--to", choices=LADDER)
    p.add_argument("--skip", action="append", default=[], choices=LADDER)
    _run_opts(p)
    p.set_defaults(fn=cmd_ladder)

    p = sub.add_parser("inject", help="fault-injection and model-mutation experiments")
    p.add_argument("scenario", nargs="*")
    p.add_argument("--all", action="store_true", help="every mutation, then every fault scenario")
    p.add_argument("--list", action="store_true")
    p.add_argument("--check", action="store_true", help="check that every mutation patch applies")
    p.add_argument("--keep-going", action="store_true",
                   help="climb the whole ladder: shows every stage that catches the bug")
    p.add_argument("--no-trace", action="store_true")
    p.add_argument("--random", type=int, default=0)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("-j", "--jobs", type=int, default=3)
    p.set_defaults(fn=cmd_inject)

    p = sub.add_parser("report", help="render summary.json files to markdown")
    p.add_argument("paths", nargs="+", help="run directories, suite directories or summary.json")
    p.add_argument("--aggregate", action="store_true", help="only the aggregate table")
    p.set_defaults(fn=cmd_report)

    p = sub.add_parser("stages", help="list the ladder stages")
    p.set_defaults(fn=cmd_stages)

    args = ap.parse_args(argv)
    # SIGTERM -> SystemExit, so cleanup paths run and child process groups are killed.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    return int(args.fn(args))
