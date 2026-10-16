"""A stand-in for scripts/run_boot.sh in launcher tests: prints a scripted console.

    fake_guest.py <scenario> [-- ignored qemu args]
"""
import sys
import time

SCENARIOS = {
    # banner lines, then a verdict, then exit 0
    "pass": [("NOTICE:  BL1: v2.16.0", 0.0), ("U-Boot 2026.10 (x)", 0.05),
             ("CHIPSIM-BAREMETAL: PASS (32 tests)", 0.05)],
    # prints, then goes silent forever: the no-output watchdog must call it a hang
    "hang": [("NOTICE:  BL1: v2.16.0", 0.0), ("[ RUN ] abort/ch0", 0.05)],
    # keeps printing but never finishes: a wall-clock timeout, not a hang
    "chatty": [(f"tick {i}", 0.1) for i in range(1000)],
    # dies mid-boot
    "crash": [("NOTICE:  BL1: v2.16.0", 0.0)],
    "panic": [("[    1.0] Kernel panic - not syncing: VFS: Unable to mount root", 0.05)],
}

name = sys.argv[1]
for text, delay in SCENARIOS[name]:
    time.sleep(delay)
    print(text, flush=True)
if name == "hang":
    time.sleep(60)
if name == "crash":
    sys.exit(3)
if name == "panic":
    time.sleep(60)
