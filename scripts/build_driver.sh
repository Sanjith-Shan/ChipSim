#!/usr/bin/env bash
# Build the ChipSim dmaengine driver (driver/) as an out-of-tree kernel module.
#
#   scripts/build_driver.sh [normal|debug]      (default: normal)
#
# Needs the kernel build tree from scripts/build_linux.sh <variant>:
#   normal  $CHIPSIM_WORK/build/linux        -> $CHIPSIM_WORK/out/driver/chipsim-dma.ko
#   debug   $CHIPSIM_WORK/build/linux-debug  -> $CHIPSIM_WORK/out/driver/chipsim-dma.debug.ko
# plus the abort test module, chipsim-dma-abort-test.ko / chipsim-dma-abort-test.debug.ko.
# The sources are copied to $CHIPSIM_WORK/build/driver-<variant>/ and built there (W=1), so
# nothing is written into the repo. virt-dma.h comes from the kernel source tree
# ($CHIPSIM_WORK/src/linux/drivers/dma, see driver/Kbuild). Also runs checkpatch.pl on the
# source and writes its report next to the build log.
# Log: $CHIPSIM_WORK/build/logs/driver-<variant>.log
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"
ROOT=$BOOT_REPO_ROOT

VARIANT=${1:-normal}
case $VARIANT in
  normal) KB=$BUILD/linux;       SUF=ko ;;
  debug)  KB=$BUILD/linux-debug; SUF=debug.ko ;;
  *) die "usage: $0 [normal|debug]" ;;
esac
KSRC=$SRC/linux
WD=$BUILD/driver-$VARIANT
LOG=$LOGS/driver-$VARIANT.log
exec > >(tee "$LOG") 2>&1

[ -f "$KB/Module.symvers" ] && [ -f "$KB/include/config/kernel.release" ] ||
  die "kernel build tree $KB is not ready: run scripts/build_linux.sh $VARIANT"
[ -f "$KSRC/drivers/dma/virt-dma.h" ] || die "$KSRC/drivers/dma/virt-dma.h missing"
KVER=$(cat "$KB/include/config/kernel.release")

mkdir -p "$WD/test" "$OUT/driver"
# Copy only on change so make stays incremental.
for f in Kbuild chipsim-dma.c test/chipsim-dma-abort-test.c; do
  cmp -s "$ROOT/driver/$f" "$WD/$f" || cp "$ROOT/driver/$f" "$WD/$f"
done

KMAKE=($NICE make -C "$KB" M="$WD" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS"
       CHIPSIM_KSRC="$KSRC" CHIPSIM_INCLUDE="$ROOT/include" W=1)
[ -n "$CCACHE" ] && KMAKE+=(CC="ccache ${CROSS_COMPILE}gcc")
log "driver[$VARIANT]: building against $KVER ($KB)"
"${KMAKE[@]}" modules

for m in chipsim-dma test/chipsim-dma-abort-test; do
  KO=$OUT/driver/$(basename "$m").$SUF
  # Strip debug info only: keeps the symbol table for oops/KASAN reports.
  "${CROSS_COMPILE}strip" --strip-debug -o "$KO.tmp" "$WD/$m.ko"
  mv "$KO.tmp" "$KO"
  VERMAGIC=$(modinfo -F vermagic "$KO" 2>/dev/null || true)
  case $VERMAGIC in
    "$KVER "*) ;;
    *) die "$KO: vermagic '$VERMAGIC' does not match kernel $KVER" ;;
  esac
  log "driver[$VARIANT]: $KO ($(stat -c %s "$KO") bytes, vermagic $VERMAGIC)"
done

CP_REPORT=$LOGS/driver-checkpatch.txt
if "$KSRC/scripts/checkpatch.pl" --no-tree --strict --max-line-length=100 \
     -f "$ROOT/driver/chipsim-dma.c" "$ROOT/driver/test/chipsim-dma-abort-test.c" \
     > "$CP_REPORT" 2>&1; then
  log "driver: checkpatch clean"
else
  log "driver: checkpatch findings ($CP_REPORT):"
  grep -E '^(ERROR|WARNING|CHECK|total):' "$CP_REPORT" || true
fi
