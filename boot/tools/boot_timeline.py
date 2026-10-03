#!/usr/bin/env python3
"""Turn a stamp_log.py boot log into a per-stage timeline (markdown table).

    boot/tools/boot_timeline.py LOG [LOG ...]

Each LOG line looks like "[ 12345.678] text" (host monotonic ms since QEMU was started).
A stage starts at the first line matching its marker and ends where the next stage starts.
With several logs, the table shows each run and the median.
"""
import re
import statistics
import sys

# (stage name, exception level, regex of the first console line of that stage)
STAGES = [
    ("QEMU start -> first BL1 output", "-", None),
    ("TF-A BL1 (boot ROM)", "EL3", r"NOTICE:  Booting Trusted Firmware"),
    ("TF-A BL2 (trusted boot firmware)", "S-EL1", r"NOTICE:  BL2: v"),
    ("TF-A BL31 (EL3 runtime) init", "EL3", r"NOTICE:  BL31: v"),
    ("U-Boot proper (BL33) to bootcmd", "EL2", r"^U-Boot 20\d\d\.\d\d"),
    ("U-Boot script + booti (load, FDT fixup)", "EL2", r"## Executing script at"),
    ("Linux kernel init", "EL2 entry, runs EL1", r"Booting Linux on physical CPU"),
    ("Userspace: BusyBox init + rcS", "EL0", r"Run /init as init process"),
    ("Shell prompt reached", "EL0", r"CHIPSIM-BOOT-OK"),
]
LINE = re.compile(r"^\[\s*([0-9.]+)\] (.*)$")


def stage_times(path):
    marks = [0.0] + [None] * (len(STAGES) - 1)
    for raw in open(path, errors="replace"):
        m = LINE.match(raw.rstrip("\n"))
        if not m:
            continue
        t, text = float(m.group(1)), m.group(2)
        for i, (_, _, rx) in enumerate(STAGES):
            if rx and marks[i] is None and re.search(rx, text):
                marks[i] = t
    return marks


def main(paths):
    runs = [stage_times(p) for p in paths]
    for p, r in zip(paths, runs):
        missing = [STAGES[i][0] for i, v in enumerate(r) if v is None]
        if missing:
            sys.exit("%s: markers not found: %s" % (p, ", ".join(missing)))
    multi = len(runs) > 1
    hdr = "| Stage | EL | starts at (ms) | duration (ms) |"
    if multi:
        hdr = "| Stage | EL | starts at (ms, median) | duration (ms, median) | durations per run (ms) |"
    print(hdr)
    print("|" + "---|" * (hdr.count("|") - 1))
    n = len(STAGES)
    for i, (name, el, _) in enumerate(STAGES):
        starts = [r[i] for r in runs]
        if i + 1 < n:
            durs = [r[i + 1] - r[i] for r in runs]
            dur = "%.0f" % statistics.median(durs)
        else:
            durs, dur = [], "-"
        row = "| %s | %s | %.0f | %s |" % (name, el, statistics.median(starts), dur)
        if multi:
            row += " %s |" % (", ".join("%.0f" % d for d in durs) or "-")
        print(row)
    total = [r[-1] for r in runs]
    print("\nTotal, QEMU start to shell: %.0f ms (median of %d run%s: %s)" % (
        statistics.median(total), len(runs), "s" if multi else "",
        ", ".join("%.0f" % t for t in total)))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1:])
