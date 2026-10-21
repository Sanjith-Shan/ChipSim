#!/usr/bin/env bash
# Run the kernel's dmatest against the chipsim-dma driver on the full ChipSim boot chain
# (ladder stage 4: unmodified kernel infrastructure on the virtual platform).
#
#   scripts/run_dmatest.sh [normal|debug] [--out DIR] [--iterations N] [--fault KIND:RATE]
#                          [--qemu-args "ARGS"] [-- QEMU-ARG...]
#
#   normal   Image + chipsim-dma.ko
#   debug    Image.debug (KASAN, DMA_API_DEBUG, lockdep) + chipsim-dma.debug.ko
#   --fault  QEMU fault injection, e.g. desc:5 (kind desc|src|dst, percent per access): then
#            dmatest failures are expected and must equal the driver's error count
#   --qemu-args  extra QEMU arguments, e.g. "-trace chipsim_dma_irq -D /tmp/q.log"
#   -- ARGS  everything after a literal -- goes to scripts/run_boot.sh as extra QEMU args,
#            verbatim (e.g. -- -qmp unix:/tmp/q.sock,server=on,wait=off -trace 'chipsim_dma_*').
#            -global chipsim-dma.fault-kind=K + fault-rate=N here also select fault mode.
#
# Steps: build the modules (driver + driver/test/chipsim-dma-abort-test, run after dmatest
# except in --fault mode), scripts/build_driver.sh, incremental), lay out an extra rootfs dir
# (lib/modules/<kver>/extra/chipsim-dma.ko, /root/chipsim-dmatest), repack the initramfs with
# scripts/repack_rootfs.sh, then driver/test/dmatest_console.py boots it through
# scripts/run_boot.sh linux on our QEMU and drives the serial console (see that file).
#
# Output (default results/dmatest/<timestamp>-<variant>/): console.log, dmesg.txt,
# summary.json {tests, failures, bytes, wall_s, ...}. Exit status 0 only if every dmatest
# thread passed and dmesg holds no BUG/KASAN/DMA-API/WARNING line.
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"
ROOT=$BOOT_REPO_ROOT

VARIANT=normal OUTDIR= ITER= FAULT=()
case "${1:-}" in normal|debug) VARIANT=$1; shift ;; esac
while [ $# -gt 0 ]; do
  case $1 in
    --out) OUTDIR=$2; shift 2 ;;
    --iterations) ITER=$2; shift 2 ;;
    --fault) FAULT+=(--fault "$2"); shift 2 ;;
    --qemu-args) FAULT+=(--qemu-args "$2"); shift 2 ;;
    --) shift; for q in "$@"; do FAULT+=("--qemu-arg=$q"); done; break ;;
    -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

case $VARIANT in
  normal) KB=$BUILD/linux;       IMG=$OUT/Image;       KO=$OUT/driver/chipsim-dma.ko
          ITER=${ITER:-500};  BOOT_TO=300;  TEST_TO=900 ;;
  debug)  KB=$BUILD/linux-debug; IMG=$OUT/Image.debug; KO=$OUT/driver/chipsim-dma.debug.ko
          ITER=${ITER:-200};  BOOT_TO=900;  TEST_TO=2400 ;;
esac
[ -f "$IMG" ] || die "$IMG missing: run scripts/build_linux.sh $VARIANT"
python3 -c 'import pexpect' 2>/dev/null || die "python3-pexpect missing (apt-get install python3-pexpect)"

"$ROOT/scripts/build_driver.sh" "$VARIANT"
KVER=$(cat "$KB/include/config/kernel.release")

OUTDIR=${OUTDIR:-$ROOT/results/dmatest/$(date +%Y%m%d-%H%M%S)-$VARIANT}
mkdir -p "$OUTDIR"
OUTDIR=$(cd "$OUTDIR" && pwd)
EXTRA=$OUTDIR/extra
rm -rf "$EXTRA"
install -D -m 0644 "$KO" "$EXTRA/lib/modules/$KVER/extra/chipsim-dma.ko"
install -D -m 0644 "${KO/chipsim-dma/chipsim-dma-abort-test}" \
  "$EXTRA/lib/modules/$KVER/extra/chipsim-dma-abort-test.ko"
install -D -m 0755 "$ROOT/driver/test/chipsim-dmatest" "$EXTRA/root/chipsim-dmatest"
"$ROOT/scripts/repack_rootfs.sh" --kernel "$VARIANT" --out "$OUTDIR/rootfs.cpio.gz" "$EXTRA"

log "dmatest[$VARIANT]: kernel $KVER, $ITER iterations, output $OUTDIR"
# Hard cap on the whole session; the console driver has its own per-step timeouts.
timeout $((BOOT_TO + 4 * TEST_TO)) python3 "$ROOT/driver/test/dmatest_console.py" \
  --run-boot "$ROOT/scripts/run_boot.sh" --kernel "$VARIANT" --initrd "$OUTDIR/rootfs.cpio.gz" \
  --out "$OUTDIR" --iterations "$ITER" --boot-timeout "$BOOT_TO" --test-timeout "$TEST_TO" "${FAULT[@]}"
