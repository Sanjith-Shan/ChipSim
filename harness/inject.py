"""`harness inject`: prove the ladder localizes failures, with reproducible experiments.

Two kinds of scenario:

  fault-*   the good QEMU with its fault-injection properties on (spec 9;
            `-global chipsim-dma.fault-kind=... fault-rate=... fault-seed=...`): which stage
            notices a bus error storm, and does the recovery firmware survive it?
  mut-*     a "model bug": one single-line mutation patch from harness/mutations/ applied to
            the QEMU device source, built into its own binary under
            $CHIPSIM_WORK/out/qemu-mut/<name>/ (the good build is never touched), then the
            ladder is climbed with that binary. Which stage fails first, how long did it take?

How a mutant is built without touching scripts/build_qemu.sh or the good tree: a shadow copy
of the files build_qemu.sh reads (the script itself, versions.env, the register header and
qemu/) gets the patch, and the shadow's build_qemu.sh runs with CHIPSIM_WORK pointing at a
separate work root ($CHIPSIM_WORK/mut-qemu) whose src/qemu is a `git clone --shared` of the
good checkout. All mutants share that one build tree, so after the first full build each
mutant is an incremental rebuild of chipsim_dma.c plus a link; the result is copied out.
"""

from __future__ import annotations

import datetime as dt
import hashlib
import json
import shutil
import subprocess
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

from harness.common import REPO, new_run_dir, out_dir, rel, run_logged, work_dir
from harness.ladder import climb
from harness.result import NOT_RUN, PASS, Context, StageResult
from harness.stages import LADDER, STAGES
from harness.summary import build_summary, table, write_summary

MUTATIONS_DIR = REPO / "harness" / "mutations"
# The models stage (SystemC, RTL) does not involve QEMU: a QEMU mutant cannot change it.
MUTANT_LADDER = [s for s in LADDER if s != "models"]


@dataclass
class Scenario:
    name: str
    kind: str                 # fault | mutation
    title: str
    expect: str               # what a working ladder should report, in words
    stages: list[str]
    qemu_args: list[str] = field(default_factory=list)
    baremetal_bin: str | None = None   # relative to $CHIPSIM_WORK/out
    patch: Path | None = None


def _fault(kind: str, rate: int, seed: int = 1) -> list[str]:
    return ["-global", f"chipsim-dma.fault-kind={kind}", "-global", f"chipsim-dma.fault-rate={rate}",
            "-global", f"chipsim-dma.fault-seed={seed}"]


FAULTS: list[Scenario] = [
    Scenario("fault-src", "fault", "10% of source reads fail (standard firmware)",
             "baremetal FAIL: the standard tests run with injection off and must notice",
             ["baremetal"], _fault("src", 10)),
    Scenario("fault-dst", "fault", "10% of destination writes fail (standard firmware)",
             "baremetal FAIL", ["baremetal"], _fault("dst", 10)),
    Scenario("fault-desc", "fault", "10% of descriptor fetches fail (standard firmware)",
             "baremetal FAIL", ["baremetal"], _fault("desc", 10)),
    Scenario("fault-recovery", "fault", "5% source faults, fault-recovery firmware",
             "baremetal PASS: the firmware resumes each chain from CUR_DESC (control experiment)",
             ["baremetal"], _fault("src", 5), "baremetal/baremetal-fault.bin"),
    Scenario("fault-linux", "fault", "2% source faults under Linux dmatest",
             "linux stage reports dmatest failures with a clean driver error path, or passes "
             "if the driver retries", ["boot", "linux"], _fault("src", 2)),
]


def parse_patch_header(text: str) -> dict[str, str]:
    """`Key: value` lines before the diff (Mutation:, Expect:, Spec:)."""
    meta: dict[str, str] = {}
    for line in text.splitlines():
        if line.startswith(("diff ", "--- ", "Index:")):
            break
        if ":" in line and not line.startswith((" ", "\t")):
            k, v = line.split(":", 1)
            meta[k.strip().lower()] = v.strip()
    return meta


def mutations() -> list[Scenario]:
    out = []
    for p in sorted(MUTATIONS_DIR.glob("*.patch")):
        meta = parse_patch_header(p.read_text())
        out.append(Scenario("mut-" + p.stem, "mutation", meta.get("mutation", p.stem),
                            meta.get("expect", ""), list(MUTANT_LADDER), patch=p))
    return out


def scenarios() -> dict[str, Scenario]:
    return {s.name: s for s in FAULTS + mutations()}


# ---- mutant builds ------------------------------------------------------------------------
SHADOW_FILES = ["scripts/build_qemu.sh", "scripts/versions.env", "include/chipsim_dma_regs.h"]
SHADOW_DIRS = ["qemu/hw", "qemu/include", "qemu/tests/qtest", "qemu/patches"]


def check_patches() -> list[tuple[str, bool, str]]:
    """Every mutation patch must apply cleanly to the current device source (CI lint job)."""
    rows = []
    for p in sorted(MUTATIONS_DIR.glob("*.patch")):
        r = subprocess.run(["patch", "-p1", "--dry-run", "--forward", "-s", "-d", str(REPO),
                            "-i", str(p)], capture_output=True, text=True)
        rows.append((p.name, r.returncode == 0, (r.stdout + r.stderr).strip()))
    return rows


def build_mutant(s: Scenario, log_dir: Path) -> Path:
    """Build QEMU with the mutation applied; returns the mutant binary. Raises on failure."""
    assert s.patch is not None
    name = s.patch.stem
    good_src = work_dir() / "src" / "qemu"
    mut_work = work_dir() / "mut-qemu"
    dest = out_dir() / "qemu-mut" / name
    binary = dest / "bin" / "qemu-system-aarch64"
    key = hashlib.sha256(s.patch.read_bytes() + b"".join(
        (REPO / f).read_bytes() for f in SHADOW_FILES) + b"".join(
        f.read_bytes() for d in SHADOW_DIRS for f in sorted((REPO / d).rglob("*")) if f.is_file()
    )).hexdigest()
    stamp = dest / "stamp"
    if binary.exists() and stamp.exists() and stamp.read_text().strip() == key:
        return binary
    if not (good_src / ".git").exists():
        raise RuntimeError(f"{good_src} missing: build the good QEMU first (harness build qemu)")
    src = mut_work / "src" / "qemu"
    if not (src / ".git").exists():
        src.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "clone", "-q", "--shared", str(good_src), str(src)], check=True)
    shadow = mut_work / "repo"
    if shadow.exists():
        shutil.rmtree(shadow)
    for f in SHADOW_FILES:
        (shadow / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / f, shadow / f)
    for d in SHADOW_DIRS:
        if (REPO / d).exists():
            shutil.copytree(REPO / d, shadow / d)
    r = subprocess.run(["patch", "-p1", "--forward", "-d", str(shadow), "-i", str(s.patch)],
                       capture_output=True, text=True)
    (log_dir / f"{name}.patch.log").write_text(r.stdout + r.stderr)
    if r.returncode:
        raise RuntimeError(f"{s.patch.name} does not apply: {(r.stdout + r.stderr).strip()[:200]}")
    # ccache: relative paths + no cwd in the hash, so mutants share objects with each other.
    res = run_logged([str(shadow / "scripts" / "build_qemu.sh"), "-j", "3"],
                     log_dir / f"{name}.build.log", 3 * 3600,
                     env={"CHIPSIM_WORK": str(mut_work), "CCACHE_BASEDIR": str(mut_work),
                          "CCACHE_NOHASHDIR": "1"})
    if not res.ok:
        raise RuntimeError(f"mutant build failed ({rel(res.log)}): {res.tail(1)}")
    (dest / "bin").mkdir(parents=True, exist_ok=True)
    shutil.copy2(mut_work / "out" / "qemu" / "bin" / "qemu-system-aarch64", binary)
    share = dest / "share"
    if not share.exists():
        share.symlink_to(out_dir() / "qemu" / "share")   # firmware blobs, found via ../share
    stamp.write_text(key + "\n")
    return binary


# ---- running ------------------------------------------------------------------------------
def caught_stage(results: Sequence[StageResult],
                 baseline: dict[str, str] | None) -> StageResult | None:
    """First stage that fails here but passed on the good build (the baseline). Without a
    baseline, simply the first failure. A stage already failing on the good build cannot
    claim to have caught the injected bug."""
    for r in results:
        if r.ok or r.status == NOT_RUN:
            continue
        if baseline is None or baseline.get(r.stage) == PASS:
            return r
    return None


def run_scenario(s: Scenario, inject_dir: Path, keep_going: bool = False, trace: bool = True,
                 random: int = 0, seed: int = 1, jobs: int = 3,
                 baseline: dict[str, str] | None = None) -> dict[str, Any]:
    run_dir = inject_dir / s.name
    run_dir.mkdir(parents=True, exist_ok=True)
    ctx = Context(run_dir=run_dir, qemu_args=list(s.qemu_args), trace=trace, random=random,
                  seed=seed, jobs=jobs)
    if s.baremetal_bin:
        ctx.baremetal_bin = out_dir() / s.baremetal_bin
    row: dict[str, Any] = {"scenario": s.name, "kind": s.kind, "title": s.title,
                           "expect": s.expect, "run_dir": rel(run_dir)}
    if s.kind == "mutation":
        t0 = time.monotonic()
        try:
            ctx.qemu = build_mutant(s, run_dir)
        except (RuntimeError, subprocess.CalledProcessError) as e:
            row.update(caught_by=None, status="error", reason=f"mutant build: {e}")
            return row
        row["build_s"] = round(time.monotonic() - t0, 1)
        row["qemu"] = rel(ctx.qemu)
    started = dt.datetime.now(dt.timezone.utc)
    t0 = time.monotonic()
    # A stage that already fails on the good build must not stop the climb (or be credited
    # with the catch): the climb continues past it and stops at the first new failure.
    known_bad = [k for k, v in (baseline or {}).items() if v != PASS]
    results = climb(STAGES, s.stages, ctx, keep_going=keep_going, tolerate=known_bad)
    summary = build_summary(f"inject/{s.name}", run_dir, results, started,
                            time.monotonic() - t0, context={"scenario": s.name,
                                                            "qemu_args": s.qemu_args,
                                                            "qemu": rel(ctx.qemu)})
    write_summary(run_dir, summary)
    bad = caught_stage(results, baseline)
    if baseline is not None:
        row["baseline_failing"] = [k for k, v in baseline.items() if v != PASS]
    row["summary"] = rel(run_dir / "summary.json")
    row["stages"] = {r.stage: r.status for r in results}
    if bad is None:
        row.update(caught_by=None, status="pass", reason="",
                   detection_s=None)
    else:
        upto = results[:results.index(bad) + 1]
        row.update(caught_by=bad.stage, status=bad.status, reason=bad.reason,
                   detection_s=round(sum(r.duration_s for r in upto), 1),
                   in_stage_s=bad.metrics.get("first_fail_s"), triage=bad.triage)
    row["also_failed"] = [r.stage for r in results if not r.ok and r.status != "not-run"
                          and r is not bad]
    print(table(results), flush=True)
    return row


def inject_table(rows: Sequence[dict[str, Any]]) -> str:
    md = ["| Scenario | What | Caught by | Status | Detection (s) | Reason | Triage |",
          "|---|---|---|---|---|---|---|"]
    for r in rows:
        caught = r.get("caught_by") or ("(passed)" if r.get("status") == "pass" else "-")
        det = r.get("detection_s")
        md.append(f"| {r['scenario']} | {r['title']} | {caught} | {r.get('status')} | "
                  f"{'-' if det is None else det} | {str(r.get('reason', ''))[:120].replace('|', '/')} | "
                  f"{'`' + r['triage'] + '`' if r.get('triage') else '-'} |")
    return "\n".join(md) + "\n"


def run_inject(names: Sequence[str], keep_going: bool = False, trace: bool = True,
               random: int = 0, seed: int = 1, jobs: int = 3) -> tuple[Path, list[dict[str, Any]]]:
    table_s = scenarios()
    unknown = [n for n in names if n not in table_s]
    if unknown:
        raise ValueError(f"unknown scenario(s) {unknown}; known: {', '.join(table_s)}")
    inject_dir = new_run_dir("inject")
    rows = []
    baseline: dict[str, str] | None = None
    if any(table_s[n].kind == "mutation" for n in names):
        print("[inject] baseline: the good QEMU on the mutant ladder", flush=True)
        base = run_scenario(Scenario("baseline", "baseline", "good build (no mutation)",
                                     "every stage passes", list(MUTANT_LADDER)),
                            inject_dir, True, trace, random, seed, jobs)
        baseline = base["stages"]
        rows.append(base)
    for n in names:
        print(f"[inject] {n}: {table_s[n].title}", flush=True)
        sc = table_s[n]
        rows.append(run_scenario(sc, inject_dir, keep_going, trace, random, seed, jobs,
                                 baseline if sc.kind == "mutation" else None))
        (inject_dir / "inject.json").write_text(json.dumps(rows, indent=2) + "\n")
    (inject_dir / "inject.md").write_text(inject_table(rows))
    return inject_dir, rows

