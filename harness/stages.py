"""The bring-up ladder's stages. Each takes a Context and returns a StageResult; none raises.

    0  spec        regmap check + check-docs, vector compile --check
    1  smoke       qtest subset: ID/CAPS/reset values and one transfer
    1b qtest       the full qtest suite
       models      SystemC CTest + RTL lint/unit tests
       crosscheck  directed (+ N random) vectors across every model
    2  baremetal   TF-A -> U-Boot -> bare-metal test, wait for CHIPSIM-BAREMETAL: PASS
    3  boot        TF-A -> U-Boot -> Linux shell; banners in order, DMA node in the guest DT
    4  linux       driver + dmatest (scripts/run_dmatest.sh)
"""

from __future__ import annotations

import json
import re
import sys
import time
from pathlib import Path
from typing import Callable

from harness import triage
from harness.common import REPO, CmdResult, clean_console, out_dir, rel, run_logged
from harness.console import (BAREMETAL_BANNERS, LINUX_BANNERS, Timeline, lines_from_text,
                             parse_test_lines,
                             parse_timeline, parse_verdict, VERDICT_RX)
from harness.qemu import Event, QemuRun
from harness.result import ERROR, FAIL, HANG, PASS, TIMEOUT, Context, StageResult

StageFn = Callable[[Context], StageResult]

# qtest_add_func() prefixes the target arch: the GLib paths are /aarch64/chipsim-dma/<name>.
SMOKE_TESTS = ["/aarch64/chipsim-dma/reset-values", "/aarch64/chipsim-dma/single"]
CROSSCHECK_MODELS = "spec-py,qemu,sc-lt,sc-at,rtl"
GUEST_FAIL = {
    "kernel panic": r"Kernel panic - not syncing[^\n]*",
    "kernel oops": r"Internal error: Oops[^\n]*",
    "U-Boot exception": r"\"Synchronous Abort\" handler[^\n]*",
    "U-Boot image error": r"(Bad Linux ARM64 Image magic|Wrong Ramdisk Image Format)[^\n]*",
    "U-Boot gave up": r"chipsim: (booti returned|bare-metal test returned)[^\n]*",
}


# ---- host-side command stages -------------------------------------------------------------
def _steps(ctx: Context, stage: str, steps: list[tuple[str, list[str], float]],
           env: dict[str, str] | None = None) -> tuple[StageResult, list[CmdResult]]:
    """Run commands in order, stop at the first failure."""
    d = ctx.stage_dir(stage)
    res = StageResult(stage, PASS)
    done: list[CmdResult] = []
    for name, argv, timeout in steps:
        r = run_logged(argv, d / f"{name}.log", timeout * ctx.timeout_scale, env=env)
        done.append(r)
        res.add(name, r.log)
        if not r.ok:
            last = next((ln for ln in reversed(r.output.splitlines()) if ln.strip()), "")
            why = "timed out" if r.timed_out else f"exit {r.rc}"
            res.status = TIMEOUT if r.timed_out else FAIL
            res.reason = f"{name}: {why}: {last.strip()[:160]}"
            break
    res.counts = {"steps": len(steps), "passed": sum(r.ok for r in done)}
    return res, done


def stage_spec(ctx: Context) -> StageResult:
    py = sys.executable
    vec_out = ctx.stage_dir("spec") / "vectors"
    directed = sorted(str(p.relative_to(REPO)) for p in (REPO / "vectors" / "directed").glob("*.yaml"))
    res, _ = _steps(ctx, "spec", [
        ("regmap-check", [py, "-m", "tools.regmap", "check"], 120),
        ("regmap-check-docs", [py, "-m", "tools.regmap", "check-docs"], 120),
        ("vectors-compile-check",
         [py, "-m", "vectors.compile", *directed, "--out", str(vec_out), "--check"], 600),
    ])
    res.counts["vectors"] = len(directed)
    return res


_TAP = re.compile(r"^(ok|not ok) \d+ (\S+)", re.M)
_QTEST_ERR = re.compile(r"^(Bail out!.*|.*ERROR:.*|qemu-system-aarch64: .*|.*assertion.*failed.*)$",
                        re.M)


def first_error(output: str) -> str:
    """The most telling line of a failed qtest/GLib run (not just the last line)."""
    m = _QTEST_ERR.search(output)
    return m[1].strip()[:200] if m else ""


def _qtest(ctx: Context, stage: str, paths: list[str], timeout: float) -> StageResult:
    if not ctx.qtest.exists() or not ctx.qemu.exists():
        return StageResult(stage, ERROR, reason=f"missing {ctx.qtest if not ctx.qtest.exists() else ctx.qemu}: "
                                                "run `python -m harness build qemu`")
    argv = ["timeout", "--kill-after=10", str(int(timeout * ctx.timeout_scale)),
            str(ctx.qtest), "--tap", *[a for p in paths for a in ("-p", p)]]
    res, runs = _steps(ctx, stage, [("qtest", argv, timeout + 30)],
                       env={"QTEST_QEMU_BINARY": str(ctx.qemu)})
    out = runs[0].output
    results = _TAP.findall(out)
    failed = [name for status, name in results if status == "not ok"]
    res.counts = {"tests": len(results), "passed": len(results) - len(failed),
                  "failed": len(failed)}
    msg = first_error(out)
    if failed:
        res.status = FAIL
        res.reason = f"{len(failed)} failed: {', '.join(failed[:4])}" + (f"; {msg}" if msg else "")
    elif res.status != PASS and msg:
        # A g_assert() aborts the binary: no 'not ok' line, but the error line says why.
        passed = ", ".join(n.rsplit("/", 1)[-1] for _, n in results) or "none"
        res.counts["aborted"] = 1
        res.reason = f"qtest aborted after {len(results)} ok ({passed}): {msg}"
    elif res.status == PASS and paths and len(results) < len(paths):
        res.status, res.reason = FAIL, f"expected {len(paths)} tests, TAP reported {len(results)}"
    elif res.status == PASS and not results:
        res.status, res.reason = FAIL, "no TAP results: did the qtest binary start?"
    return res


def stage_smoke(ctx: Context) -> StageResult:
    return _qtest(ctx, "smoke", SMOKE_TESTS, 120)


def stage_qtest(ctx: Context) -> StageResult:
    return _qtest(ctx, "qtest", [], 900)


_CTEST = re.compile(r"(\d+)% tests passed, (\d+) tests failed out of (\d+)")


def stage_models(ctx: Context) -> StageResult:
    res, runs = _steps(ctx, "models", [
        ("systemc", ["scripts/build_systemc.sh", "-j", str(ctx.jobs), "--test"], 3600),
        ("rtl", ["scripts/build_rtl.sh", "--test"], 3600),
    ], env={"JOBS": str(ctx.jobs)})
    if runs and (m := _CTEST.search(runs[0].output)):
        res.counts.update(ctest_tests=int(m[3]), ctest_failed=int(m[2]))
    return res


def stage_crosscheck(ctx: Context) -> StageResult:
    d = ctx.stage_dir("crosscheck")
    py = sys.executable
    steps: list[tuple[str, list[str], float]] = []
    vec_args = ["--vectors", "vectors/directed"]
    if ctx.random:
        rnd = d / "random"
        steps.append(("gen-random", [py, "-m", "vectors.gen", "--seed", str(ctx.seed),
                                     "--count", str(ctx.random), "--out", str(rnd)], 600))
        vec_args += ["--vectors", str(rnd)]
    cc = [py, "-m", "harness.crosscheck", "--models", CROSSCHECK_MODELS, *vec_args,
          "--out", str(d / "out"), "-j", str(ctx.jobs)]
    if ctx.qemu != out_dir() / "qemu" / "bin" / "qemu-system-aarch64":
        cc += ["--runner", f"qemu={py} {REPO / 'qemu' / 'run_vec.py'} --qemu {ctx.qemu}"]
    steps.append(("crosscheck", cc, 3600))
    res, _ = _steps(ctx, "crosscheck", steps)
    summary = d / "out" / "summary.json"
    if summary.exists():
        s = json.loads(summary.read_text())
        res.add("summary", summary)
        res.counts = {"vectors": s.get("vectors", 0), "clean": s.get("vectors_clean", 0),
                      "divergences": s.get("divergences_total", 0)}
        res.metrics = {"divergences_by_class": s.get("divergences_by_class", {}),
                       "seed": ctx.seed, "random": ctx.random}
        if res.status == FAIL and s.get("divergences_total"):
            bundles = sorted((d / "out" / "divergences").glob("*")) if (d / "out" / "divergences").exists() else []
            res.reason = (f"{s['divergences_total']} divergences {s.get('divergences_by_class')}"
                          + (f"; first bundle {rel(bundles[0])}" if bundles else ""))
            if bundles:
                res.triage = rel(bundles[0])
    return res


# ---- guest stages (through the QEMU launcher) ---------------------------------------------
def _event_status(ev: Event) -> str:
    return {"idle": HANG, "wall": TIMEOUT}.get(ev.kind, FAIL)


def _triage_kind(ev: Event) -> str:
    """Event kind -> triage kind: a no-output watchdog is a hang, a QEMU exit a crash."""
    return {"idle": "hang", "wall": "timeout", "exit": "crash"}.get(ev.kind, "fail")


def _triage(run: QemuRun, res: StageResult, kind: str, detected: float, tl: Timeline,
            elf: Path | None = None) -> None:
    tri = triage.collect(run, res.stage, kind, res.reason, detected, tl, elf)
    res.triage = rel(tri.path)
    res.metrics["diagnosis"] = tri.diagnosis
    print(f"  [{res.stage}] triage: {rel(tri.path)}", file=sys.stderr)


def _wall(ctx: Context, s: float) -> float:
    return s * ctx.timeout_scale


def stage_baremetal(ctx: Context) -> StageResult:
    d = ctx.stage_dir("baremetal")
    argv = [str(REPO / "scripts" / "run_boot.sh"), "baremetal", "--qemu", str(ctx.qemu)]
    elf = None
    if ctx.baremetal_bin:
        argv += ["--bin", str(ctx.baremetal_bin)]
        elf = ctx.baremetal_bin.with_suffix(".elf")
    # The abort and soft-reset tests race the engine in virtual time: they need the virtual
    # clock tied to executed instructions (baremetal/README.md). Given twice (if run_boot.sh
    # adds it too) QEMU merges the options, so passing it here is always safe.
    run = QemuRun(argv, d, wall_timeout=_wall(ctx, 240), idle_timeout=_wall(ctx, 45),
                  trace=ctx.trace, extra_qemu_args=["-icount", "shift=0", *ctx.qemu_args])
    res = StageResult("baremetal", PASS)
    t0 = time.monotonic()
    run.start()
    ev = run.expect({"verdict": VERDICT_RX}, fail=GUEST_FAIL)
    tl = parse_timeline(run.lines, BAREMETAL_BANNERS)
    tests = parse_test_lines(run.lines)
    res.counts = {"passed": len(tests.ok), "failed": len(tests.failed)}
    res.metrics["boot_stages"] = tl.stage_times()
    if tests.first_fail_t is not None:
        res.metrics["first_fail_s"] = round(tests.first_fail_t, 3)
    if ev.kind == "match":
        v = parse_verdict(ev.match[0] if ev.match else "")
        assert v is not None
        res.counts.update(run=v.run, failed=v.failed)
        if not v.passed:
            first = tests.failed[0] if tests.failed else ("?", "")
            res.status = FAIL
            res.reason = f"{v.line}; first failure {first[0]}: {first[1][:140]}"
            _triage(run, res, "fail", ev.t, tl, elf)
        else:
            run.expect({}, timeout=10)  # let PSCI SYSTEM_OFF end QEMU
    else:
        res.status = _event_status(ev)
        last = tl.last.label if tl.last else "none"
        res.reason = (f"{ev.detail or ev.key}" + (f": {ev.match[0][:120]}" if ev.match else "")
                      + f" (last boot stage: {last})")
        _triage(run, res, _triage_kind(ev), ev.t, tl, elf)
    run.stop()
    # Re-read the timeline once the console reader has drained: expect() can return on the
    # verdict text before that line has been appended to run.lines (docs/bugs/experiments.md X4).
    tl = parse_timeline(run.lines, BAREMETAL_BANNERS)
    res.metrics["boot_stages"] = tl.stage_times()
    if res.status == PASS and tl.missing:
        res.status, res.reason = FAIL, f"boot banners missing: {', '.join(tl.missing)}"
    res.duration_s = round(time.monotonic() - t0, 3)
    res.add("console", run.console_path)
    if run.trace_path.exists():
        res.add("trace", run.trace_path)
    return res


DT_NODE = "dma@b000000"
DT_COMPAT = "chipsim,dma-1.0"


def stage_boot(ctx: Context) -> StageResult:
    d = ctx.stage_dir("boot")
    argv = [str(REPO / "scripts" / "run_boot.sh"), "linux", "--qemu", str(ctx.qemu),
            "--append", "nokaslr"]  # nokaslr: triage can symbolize kernel PCs against vmlinux
    run = QemuRun(argv, d, wall_timeout=_wall(ctx, 420), idle_timeout=_wall(ctx, 90),
                  trace=ctx.trace, extra_qemu_args=ctx.qemu_args)
    res = StageResult("boot", PASS)
    t0 = time.monotonic()
    run.start()
    ev = run.expect({"shell": r"CHIPSIM-BOOT-OK (\S+)"}, fail=GUEST_FAIL)
    if ev.kind == "match":
        assert ev.match is not None
        res.metrics["kernel"] = ev.match[1]
        # The guest's own view of the DMA node. The command text echoed back by the shell
        # contains neither marker, so a match can only come from the command output.
        run.send(f"cat /proc/device-tree/{DT_NODE}/compatible; echo; "
                 f"ls /sys/firmware/devicetree/base/ | grep -c '^dma@b000000$'; echo DT-$((40+2))")
        dt = run.expect({"compat": re.escape(DT_COMPAT), "end": r"DT-42"}, timeout=30)
        if dt.kind == "match" and dt.key == "compat":
            run.expect({"end": r"DT-42"}, timeout=30)
            res.metrics["dt_node"] = f"/proc/device-tree/{DT_NODE}: compatible = {DT_COMPAT}"
        else:
            res.status = FAIL
            res.reason = f"DMA node /{DT_NODE} with compatible {DT_COMPAT!r} not visible in the guest DT"
            _triage(run, res, "fail", dt.t, parse_timeline(run.lines, LINUX_BANNERS))
    else:
        res.status = _event_status(ev)
        tl = parse_timeline(run.lines, LINUX_BANNERS)
        last = tl.last.label if tl.last else "none"
        res.reason = (f"{ev.detail or ev.key}" + (f": {ev.match[0][:120]}" if ev.match else "")
                      + f" (last boot stage: {last})")
        _triage(run, res, _triage_kind(ev), ev.t, tl)
    run.stop()
    tl = parse_timeline(run.lines, LINUX_BANNERS)  # after the reader has drained (X4)
    res.metrics["boot_stages"] = tl.stage_times()
    res.counts = {"banners_seen": len(tl.hits), "banners_required": sum(b.required for b in LINUX_BANNERS)}
    if res.status == PASS and (tl.missing or not tl.in_order):
        res.status = FAIL
        res.reason = (f"boot banners missing: {', '.join(tl.missing)}" if tl.missing
                      else f"boot banners out of order: {' -> '.join(tl.seen)}")
    res.duration_s = round(time.monotonic() - t0, 3)
    res.add("console", run.console_path)
    if run.trace_path.exists():
        res.add("trace", run.trace_path)
    return res


def dmatest_forwards_qemu_args(script: Path) -> bool:
    """Does run_dmatest.sh pass `-- <qemu args>` through to run_boot.sh? Needed for QMP
    triage, --trace and fault injection in stage 4 (see harness/README.md)."""
    return bool(re.search(r"^\s*--\)", script.read_text(), re.M))


def stage_linux(ctx: Context) -> StageResult:
    """Stage 4. scripts/run_dmatest.sh owns the guest session (build module, repack initramfs,
    boot, load, dmatest, dmesg splat check) and writes its own summary.json."""
    d = ctx.stage_dir("linux")
    script = REPO / "scripts" / "run_dmatest.sh"
    if not script.exists():
        return StageResult("linux", ERROR,
                           reason="scripts/run_dmatest.sh not present (Linux driver component not delivered)")
    forwards = dmatest_forwards_qemu_args(script)
    if ctx.qemu_args and not forwards:
        return StageResult("linux", ERROR, reason="cannot apply QEMU options (fault injection): "
                           "scripts/run_dmatest.sh does not forward `-- <qemu args>`")
    out = d / "dmatest"
    argv = [str(script), "normal", "--out", str(out)]
    res = StageResult("linux", PASS)
    last_line = ""
    t0 = time.monotonic()
    wall = _wall(ctx, 4200)  # run_dmatest.sh's own cap is boot 300 s + 4 x test 900 s
    run: QemuRun | None = None
    if forwards:
        run = QemuRun(argv, d, wall_timeout=wall, idle_timeout=_wall(ctx, 900), trace=ctx.trace,
                      extra_qemu_args=ctx.qemu_args, env=ctx.qemu_env())
        run.start()
        ev = run.expect({}, fail=GUEST_FAIL)
        rc = run.exit_code if ev.kind == "exit" else None
        last_line = next((x.text for x in reversed(run.lines) if x.text.strip()), "")
        if ev.kind != "exit":
            # Hang or timeout: QEMU is still up, so QMP triage sees the live guest.
            res.status = _event_status(ev)
            res.reason = f"{ev.detail or ev.key}" + (f": {ev.match[0][:120]}" if ev.match else "")
            _use_guest_console(run, out)
            _triage(run, res, _triage_kind(ev), ev.t, parse_timeline(run.lines, LINUX_BANNERS))
        run.stop()
        res.add("log", run.console_path)
        if run.trace_path.exists():
            res.add("trace", run.trace_path)
    else:
        r = run_logged(argv, d / "run_dmatest.log", wall, env=ctx.qemu_env())
        rc = None if r.timed_out else r.rc
        last_line = next((ln for ln in reversed(r.output.splitlines()) if ln.strip()), "")
        res.add("log", r.log)
        res.metrics["note"] = ("no QMP triage or --trace in this stage: run_dmatest.sh does not "
                               "forward QEMU arguments")
        if r.timed_out:
            res.status, res.reason = TIMEOUT, f"run_dmatest.sh timed out after {wall:.0f} s"
    summary = out / "summary.json"
    if summary.exists():
        s = json.loads(summary.read_text())
        res.add("dmatest summary", summary)
        res.add("guest console", out / "console.log")
        res.counts = {"tests": int(s.get("tests", 0)), "failures": int(s.get("failures", 0)),
                      "bytes": int(s.get("bytes", 0))}
        res.metrics["dmatest_wall_s"] = s.get("wall_s")
        problems = s.get("problems") or []
        if res.status == PASS and (rc != 0 or problems or not s.get("ok", False)):
            res.status = FAIL
            res.reason = (f"run_dmatest.sh exit {rc}: " + "; ".join(map(str, problems))[:200]
                          if problems else f"run_dmatest.sh exit {rc}")
    elif res.status == PASS:
        res.status = FAIL
        res.reason = f"run_dmatest.sh exit {rc}, no summary.json: {last_line.strip()[:160]}"
    if run is not None and res.status == FAIL and res.triage is None:
        _use_guest_console(run, out)
        _triage(run, res, "fail", run.now(), parse_timeline(run.lines, LINUX_BANNERS))
    res.duration_s = round(time.monotonic() - t0, 3)
    return res


def _use_guest_console(run: QemuRun, out: Path) -> None:
    """run_dmatest.sh's stdout is its own progress log; the guest's serial console is in
    <out>/console.log (raw). Triage wants the guest's: banners, U-Boot reloc line, last words."""
    guest = out / "console.log"
    if guest.exists():
        run.lines = lines_from_text(clean_console(guest.read_text(errors="replace")), dt=0.0)


# ---- registry -----------------------------------------------------------------------------
STAGES: dict[str, StageFn] = {
    "spec": stage_spec,
    "smoke": stage_smoke,
    "qtest": stage_qtest,
    "models": stage_models,
    "crosscheck": stage_crosscheck,
    "baremetal": stage_baremetal,
    "boot": stage_boot,
    "linux": stage_linux,
}
LADDER = list(STAGES)
STAGE_DOC = {
    "spec": "regmap check + check-docs, directed vectors compile --check on the spec model",
    "smoke": "qtest subset: ID/CAPS/reset values and one transfer",
    "qtest": "full qtest suite of the QEMU device",
    "models": "SystemC CTest + RTL lint and unit tests",
    "crosscheck": "directed (+ --random N) vectors on spec-py, qemu, sc-lt, sc-at, rtl",
    "baremetal": "TF-A -> U-Boot -> bare-metal test: CHIPSIM-BAREMETAL: PASS",
    "boot": "TF-A -> U-Boot -> Linux shell, banners in order, DMA node in the guest DT",
    "linux": "driver + dmatest (scripts/run_dmatest.sh)",
}
STEP_LABEL = {"spec": "0", "smoke": "1", "qtest": "1b", "models": "1b", "crosscheck": "1b",
              "baremetal": "2", "boot": "3", "linux": "4"}
