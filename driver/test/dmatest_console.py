#!/usr/bin/env python3
"""Boot the ChipSim platform and run the kernel's dmatest against chipsim-dma over the serial console.

Called by scripts/run_dmatest.sh, which builds the module and the initramfs. This script owns
the console: it boots through scripts/run_boot.sh (TF-A -> U-Boot -> Linux on our QEMU), loads
the module, checks the probe and the interrupts, runs several dmatest passes, collects the
dmatest summaries, the driver's debugfs counters and the full dmesg, unloads everything and
powers off. It exits non-zero on any dmatest failure, any missing expected output, and any
kernel splat (BUG:, KASAN, DMA-API, WARNING:, ...) in dmesg.

Output in --out: console.log (raw serial), dmesg.txt, summary.json.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time

import pexpect

GUEST_TOOL = "/root/chipsim-dmatest"
MODULE = "chipsim-dma"
ABORT_TEST = "chipsim-dma-abort-test"
ABORT_RE = re.compile(r"chipsim_dma_abort_test: (?P<chan>\S+): (?P<res>PASS|FAIL) (?P<msg>.*?)\r?$",
                      re.M)

SUMMARY_RE = re.compile(
    r"dmatest: (?P<thread>\S+): summary (?P<tests>\d+) tests, (?P<failures>\d+) failures "
    r"(?P<iops>[\d.]+) iops (?P<kbps>\d+) KB/s \((?P<err>-?\d+)\)")
STATS_CH_RE = re.compile(
    r"^ch(?P<ch>\d) transfers=(?P<transfers>\d+) bytes=(?P<bytes>\d+) errors=(?P<errors>\d+) "
    r"aborts=(?P<aborts>\d+) last_err=(?P<last_err>\d+)$", re.M)
STATS_PERF_RE = re.compile(r"^(?P<k>perf_cycles|perf_bytes)=(?P<v>\d+)$", re.M)
# Any of these in dmesg fails the run.
SPLAT_RE = re.compile(r"BUG:|KASAN|DMA-API|WARNING:|Oops|Unable to handle kernel|"
                      r"possible recursive locking|inconsistent lock state|"
                      r"sleeping function called from invalid context")
# Informational banners of the debug kernel that the patterns above would match.
SPLAT_OK_RE = re.compile(r"DMA-API: (preallocated \d+ debug entries|debugging enabled by kernel config)")


def dmatest_passes(iterations: int, fault: bool) -> list[dict]:
    """The dmatest configurations run, in order. 'chans' indexes the device's channel list.

    With fault injection, passes with several threads on one channel are left out: a dmatest
    thread that ends with failures calls dmaengine_terminate_sync() on its channel, which
    kills the other threads' in-flight transfers there (they then time out)."""
    base = {"threads_per_chan": 1, "test_buf_size": 16384, "norandom": "N", "polled": "N",
            "noverify": "N", "alignment": -1, "transfer_size": 0, "timeout": 5000,
            "verbose": "N"}
    passes = [
        {"name": "concurrent", "chans": [0, 1, 2, 3],
         "about": "all 4 channels at once, random 8-byte-aligned lengths and offsets",
         "params": {**base, "iterations": iterations}},
        {"name": "queued", "chans": [0],
         "about": "4 threads on one channel: several transactions queued behind the active one",
         "params": {**base, "threads_per_chan": 4, "iterations": max(1, iterations // 2)}},
        {"name": "polled", "chans": [1],
         "about": "completion by tx_status polling (dma_sync_wait) + terminate_sync per test",
         "params": {**base, "polled": "Y", "iterations": max(1, iterations // 4)}},
        {"name": "large", "chans": [2, 3],
         "about": "fixed 256 KiB copies (64 x 4 KiB pages: page-boundary chunk splits)",
         "params": {**base, "norandom": "Y", "test_buf_size": 262144,
                    "iterations": max(1, iterations // 25)}},
    ]
    return [p for p in passes if not fault or p["params"]["threads_per_chan"] == 1]


class Console:
    """Serial console of one QEMU boot, driven with pexpect."""

    def __init__(self, cmd: list[str], logpath: str):
        self.log = open(logpath, "w", encoding="utf-8", errors="replace")
        self.child = pexpect.spawn(cmd[0], cmd[1:], encoding="utf-8", codec_errors="replace",
                                   timeout=60, maxread=1 << 16,
                                   dimensions=(50, 4000))
        self.child.logfile_read = self.log
        self.seq = 0

    def expect(self, pattern, timeout: float) -> re.Match:
        self.child.expect(pattern, timeout=timeout)
        return self.child.match

    def sh(self, cmd: str, timeout: float = 60) -> tuple[int, str]:
        """Run cmd in the guest shell; return (exit status, output).

        Output is framed by numbered markers, so the reply to an earlier (timed-out) command
        can never be taken for this one. The echoed command line never matches them: it shows
        '@@B<n>;' and '$?', not '@@B<n>' + newline and digits. The serial console ends lines
        with '\\r\\r\\n'."""
        self.seq += 1
        n = self.seq
        self.child.sendline(f"echo @@B{n}; {cmd}; echo @@E{n}=$?@@")
        self.child.expect(rf"@@B{n}\r*\n", timeout=timeout)
        self.child.expect(rf"@@E{n}=(\d+)@@", timeout=timeout)
        return int(self.child.match.group(1)), self.child.before.replace("\r", "")

    def close(self) -> None:
        if self.child.isalive():
            self.child.terminate(force=True)
        self.log.close()


class Run:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.problems: list[str] = []
        self.fault = False
        self.result: dict = {"variant": args.kernel, "initrd": args.initrd, "tests": 0,
                             "failures": 0, "bytes": 0, "passes": []}

    def check(self, ok: bool, what: str) -> bool:
        if not ok:
            self.problems.append(what)
            print(f"dmatest_console: FAIL: {what}", file=sys.stderr)
        return ok

    def must(self, con: Console, cmd: str, timeout: float = 60) -> str:
        rc, out = con.sh(cmd, timeout)
        self.check(rc == 0, f"guest command failed (rc {rc}): {cmd}")
        return out

    def run(self) -> int:
        a = self.args
        os.makedirs(a.out, exist_ok=True)
        t0 = time.monotonic()
        # A big log buffer as well as the guest-side drain: fault runs log a lot.
        boot = [a.run_boot, "linux", "--kernel", a.kernel, "--initrd", a.initrd,
                "--append", "log_buf_len=8M"]
        qemu_args = (a.qemu_args.split() if a.qemu_args else []) + (a.qemu_arg or [])
        if a.fault:
            kind, rate = a.fault.split(":")
            qemu_args += ["-global", f"chipsim-dma.fault-kind={kind}",
                          "-global", f"chipsim-dma.fault-rate={int(rate)}"]
        # Fault mode, however it was asked for (--fault or raw -global args): the last
        # setting of each property wins, as in QEMU.
        props = dict(re.findall(r"^chipsim-dma\.(fault-kind|fault-rate)=(\S*)$",
                                "\n".join(qemu_args), re.M))
        kind, rate = props.get("fault-kind", "none"), props.get("fault-rate", "0")
        self.fault = kind not in ("", "none") and rate.isdigit() and int(rate) > 0
        if self.fault:
            self.result["fault"] = {"kind": kind, "rate_pct": int(rate)}
        self.result["qemu_args"] = qemu_args
        if qemu_args:
            boot += ["--", *qemu_args]
        con = Console(boot, os.path.join(a.out, "console.log"))
        try:
            self.session(con)
        except (pexpect.TIMEOUT, pexpect.EOF) as e:
            kind = "timeout" if isinstance(e, pexpect.TIMEOUT) else "QEMU exited"
            self.check(False, f"console {kind}; last output: {con.child.before[-400:]!r}")
        finally:
            con.close()
        self.result["wall_s"] = round(time.monotonic() - t0, 1)
        self.result["ok"] = not self.problems
        self.result["problems"] = self.problems
        with open(os.path.join(a.out, "summary.json"), "w", encoding="utf-8") as f:
            json.dump(self.result, f, indent=2)
            f.write("\n")
        self.report()
        return 0 if not self.problems else 1

    def session(self, con: Console) -> None:
        a, r = self.args, self.result
        m = con.expect(r"run_boot: (\S+)", timeout=30)
        qemu = m.group(1)
        r["qemu"] = qemu
        r["qemu_version"] = subprocess.run([qemu, "--version"], capture_output=True,
                                           text=True).stdout.splitlines()[0]
        t_boot = time.monotonic()
        r["kernel"] = con.expect(r"CHIPSIM-BOOT-OK (\S+)\r*\n", timeout=a.boot_timeout).group(1)
        r["boot_s"] = round(time.monotonic() - t_boot, 1)

        # Shell up. Keep the console to crit and worse: printk output interleaves with command
        # output on the serial line and can split the lines being parsed (dmesg has it all).
        for _ in range(3):
            try:
                con.sh("true", timeout=20)
                break
            except pexpect.TIMEOUT:
                continue
        con.sh("stty columns 4000 2>/dev/null; echo 3 > /proc/sys/kernel/printk")

        if self.tests(con):
            # Unload: exercises free_chan_resources and the remove path.
            self.must(con, "rmmod dmatest")
            if not self.fault:
                self.abort_test(con)
            self.must(con, f"rmmod {MODULE.replace('-', '_')}")

        _, dmesg = con.sh(f"{GUEST_TOOL} dmesg", timeout=300)
        with open(os.path.join(self.args.out, "dmesg.txt"), "w", encoding="utf-8") as f:
            f.write(dmesg)
        splats = [ln for ln in dmesg.splitlines()
                  if SPLAT_RE.search(ln) and not SPLAT_OK_RE.search(ln)]
        r["splats"] = splats
        self.check(not splats, f"{len(splats)} kernel splat line(s) in dmesg: {splats[:5]}")

        con.child.sendline("poweroff -f")
        con.expect(pexpect.EOF, timeout=60)

    def tests(self, con: Console) -> bool:
        """Probe checks, dmatest passes, counters. False if it stopped early."""
        a, r = self.args, self.result
        # Load and probe.
        self.must(con, f"insmod /lib/modules/$(uname -r)/extra/{MODULE}.ko")
        _, probe = con.sh(f"dmesg | grep -E '{MODULE} .*ChipSim DMA'")
        r["probe"] = probe.strip()
        self.check(bool(r["probe"]), "no probe message from chipsim-dma")
        dev = self.must(con, f"{GUEST_TOOL} device").split()
        if not self.check(len(dev) == 1, f"expected one bound chipsim-dma device, got {dev}"):
            return False
        r["device"] = dev[0]
        irqs_before = self.irq_counts(con, dev[0])
        self.check(len(irqs_before) == 4, f"expected 4 IRQs in /proc/interrupts, got {irqs_before}")
        chans = self.must(con, f"{GUEST_TOOL} channels").split()
        r["channels"] = chans
        if not self.check(len(chans) == 4, f"expected 4 dmaengine channels, got {chans}"):
            return False

        # dmatest passes.
        self.must(con, "modprobe dmatest")
        for p in dmatest_passes(a.iterations, self.fault):
            names = [chans[i] for i in p["chans"]]
            kv = " ".join(f"{k}={v}" for k, v in p["params"].items())
            t = time.monotonic()
            out = self.must(con, f"{GUEST_TOOL} run {kv} {' '.join(names)}",
                            timeout=a.test_timeout)
            wall = round(time.monotonic() - t, 1)
            new = [m.groupdict() for m in SUMMARY_RE.finditer(out)]  # this pass only
            want = len(names) * p["params"]["threads_per_chan"]
            self.check(len(new) == want, f"pass {p['name']}: {len(new)} summaries, want {want}")
            for s in new:
                if self.fault:
                    continue  # failures expected; reconciled with the driver's count in totals()
                self.check(int(s["failures"]) == 0 and int(s["err"]) == 0,
                           f"pass {p['name']}: {s['thread']}: {s['failures']} failures "
                           f"(result {s['err']})")
            r["passes"].append({"name": p["name"], "about": p["about"], "channels": names,
                                "params": p["params"], "wall_s": wall, "summaries": new})

        # Counters: debugfs, hardware PERF, interrupts.
        r["debugfs"] = self.stats(con)
        r["irqs"] = {ch: n - irqs_before.get(ch, 0)
                     for ch, n in self.irq_counts(con, dev[0]).items()}
        self.totals()
        return True

    def stats(self, con: Console) -> dict:
        """The driver's debugfs stats: per-channel counters and the PERF registers."""
        out = self.must(con, f"{GUEST_TOOL} stats")
        return {"channels": [{k: int(v) for k, v in m.groupdict().items()}
                             for m in STATS_CH_RE.finditer(out)],
                **{m["k"]: int(m["v"]) for m in STATS_PERF_RE.finditer(out)}}

    def abort_test(self, con: Console) -> None:
        """chipsim-dma-abort-test.ko: terminate a running copy on every channel (see its
        header). Then each channel must show exactly one more abort and one more transfer
        (the fresh copy), no new error, and IRQ_STATUS must be clear."""
        r = self.result
        before = self.stats(con)["channels"]
        self.must(con, f"insmod /lib/modules/$(uname -r)/extra/{ABORT_TEST}.ko", timeout=300)
        _, out = con.sh(f"dmesg | grep '{ABORT_TEST.replace('-', '_')}: '")
        lines = [m.groupdict() for m in ABORT_RE.finditer(out)]
        for ln in lines:
            m = re.search(r"attempts=(\d+) inconclusive=(\d+)", ln["msg"])
            ln["attempts"], ln["inconclusive"] = (int(m[1]), int(m[2])) if m else (None, None)
        after = self.stats(con)["channels"]
        regs = self.must(con, f"cat /sys/kernel/debug/{MODULE}/{r['device']}/regs")
        m = re.search(r"IRQ_STATUS = (0x[0-9a-f]+)", regs)
        irq_status = int(m.group(1), 16) if m else None
        self.must(con, f"rmmod {ABORT_TEST.replace('-', '_')}")

        delta = [{k: a[k] - b[k] for k in ("transfers", "errors", "aborts")}
                 for a, b in zip(after, before)]
        r["abort_test"] = {"lines": lines, "delta": delta,
                           "aborts": [c["aborts"] for c in after],
                           "attempts": sum(ln["attempts"] or 0 for ln in lines),
                           "inconclusive": sum(ln["inconclusive"] or 0 for ln in lines),
                           "irq_status": irq_status}
        self.check(len(lines) == 4, f"abort test: {len(lines)} result lines, want 4")
        for ln in lines:
            self.check(ln["res"] == "PASS", f"abort test: {ln['chan']}: {ln['res']} {ln['msg']}")
        # An inconclusive attempt (copy finished before terminate) may or may not have been
        # counted as a transfer, depending on whether its DONE irq beat terminate_all.
        incon = {ln["chan"]: ln["inconclusive"] or 0 for ln in lines}
        for ch, d in enumerate(delta):
            extra = incon.get(r["channels"][ch], 0) if ch < len(r["channels"]) else 0
            self.check(d["aborts"] == 1 and d["errors"] == 0 and 1 <= d["transfers"] <= 1 + extra,
                       f"abort test: ch{ch} counter change {d}, want 1 abort, no error, "
                       f"1..{1 + extra} transfers")
        self.check(irq_status == 0, f"abort test: IRQ_STATUS {irq_status} after the test")

    @staticmethod
    def irq_counts(con: Console, dev: str) -> dict[str, int]:
        """Per-channel interrupt totals (all CPUs) from /proc/interrupts."""
        _, out = con.sh(f"grep '{dev}:ch' /proc/interrupts")
        counts = {}
        for ln in out.splitlines():
            m = re.search(rf"{re.escape(dev)}:(ch\d)", ln)
            if m:
                fields = ln.split(":", 1)[1].split()
                counts[m.group(1)] = sum(int(f) for f in fields if f.isdigit())
        return counts

    def totals(self) -> None:
        r = self.result
        sums = [s for p in r["passes"] for s in p["summaries"]]
        r["tests"] = sum(int(s["tests"]) for s in sums)
        r["failures"] = sum(int(s["failures"]) for s in sums)
        chs = r["debugfs"]["channels"]
        r["bytes"] = sum(c["bytes"] for c in chs)
        transfers = sum(c["transfers"] for c in chs)
        errors = sum(c["errors"] for c in chs)
        self.check(len(chs) == 4, "debugfs stats incomplete")
        if self.fault:
            # Every injected bus error must fail exactly one dmatest test, be counted once by
            # the driver, and leave the channel usable for the tests that follow.
            self.check(errors > 0, "fault injection on, but the driver saw no error")
            self.check(r["failures"] == errors,
                       f"dmatest failures {r['failures']} != driver errors {errors}")
            self.check(transfers + errors == r["tests"],
                       f"transfers {transfers} + errors {errors} != tests {r['tests']}")
            self.check(transfers > 0, "no transfer succeeded after the first error")
        else:
            self.check(transfers == r["tests"],
                       f"debugfs transfers {transfers} != dmatest tests {r['tests']}")
            self.check(errors == 0, f"debugfs reports {errors} errors")
        # PERF_BYTES also counts the chunks a failed transfer copied before its error.
        perf = r["debugfs"].get("perf_bytes", -1)
        self.check(perf >= r["bytes"] if self.fault else perf == r["bytes"],
                   f"PERF_BYTES {perf} vs driver byte count {r['bytes']}")
        self.check(all(r["irqs"].get(f"ch{i}", 0) > 0 for i in range(4)),
                   f"a channel took no interrupts: {r['irqs']}")

    def report(self) -> None:
        r = self.result
        print(f"dmatest: kernel {r.get('kernel')} on {r.get('qemu_version')}")
        for p in r["passes"]:
            for s in p["summaries"]:
                print(f"  [{p['name']}] {s['thread']}: summary {s['tests']} tests, "
                      f"{s['failures']} failures {s['iops']} iops {s['kbps']} KB/s ({s['err']})")
        for ln in r.get("abort_test", {}).get("lines", []):
            print(f"  [abort] {ln['chan']}: {ln['res']} {ln['msg']}")
        print(f"dmatest: {r.get('tests')} tests, {r.get('failures')} failures, "
              f"{r.get('bytes')} bytes, {r['wall_s']} s -> {'PASS' if r['ok'] else 'FAIL'}")
        for p in self.problems:
            print(f"  problem: {p}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run-boot", required=True, help="path to scripts/run_boot.sh")
    ap.add_argument("--kernel", choices=["normal", "debug"], default="normal")
    ap.add_argument("--initrd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--iterations", type=int, default=500)
    ap.add_argument("--boot-timeout", type=float, default=300)
    ap.add_argument("--test-timeout", type=float, default=900)
    ap.add_argument("--fault", metavar="KIND:RATE",
                    help="QEMU fault injection (desc|src|dst, percent per access): checks that "
                         "every failure is reported and the channels recover")
    ap.add_argument("--qemu-args", help="extra QEMU arguments (one string, split on spaces)")
    ap.add_argument("--qemu-arg", action="append",
                    help="one extra QEMU argument, passed verbatim (repeatable)")
    return Run(ap.parse_args()).run()


if __name__ == "__main__":
    sys.exit(main())
