#!/usr/bin/env bash
# Repack the boot initramfs in about a second, without re-running Buildroot.
#
#   scripts/repack_rootfs.sh [--kernel normal|debug|none] [--out FILE] [EXTRA_DIR ...]
#
# Result = rootfs-base.cpio.gz (pristine Buildroot output) followed by a second gzipped newc
# cpio archive holding, in this order (later wins on name clashes):
#   1. boot/rootfs-overlay/                       inittab (root shell on ttyAMA0), S99chipsim
#   2. $OUT/modules/<kernel>/lib/modules/<kver>/   in-tree modules of that kernel build (dmatest.ko)
#   3. every EXTRA_DIR, copied to / as-is          e.g. a dir with lib/modules/.../extra/x.ko,
#                                                  root/test.sh, etc/chipsim/rc.local
# Linux unpacks concatenated cpio archives in order and later files replace earlier ones, so the
# extras can override anything in the base. Everything is owned by root.
#
# Defaults: --kernel normal, --out $CHIPSIM_WORK/out/rootfs.cpio.gz (rootfs-debug.cpio.gz for debug).
# Hook for the harness: put the module + test script in a dir laid out like the target rootfs and
# pass it here, e.g. results/run1/extra/{lib/modules/<kver>/extra/chipsim_dma.ko,root/run.sh}; then
# `scripts/run_boot.sh linux --initrd <that cpio.gz>`. If a .ko is added under lib/modules/<kver>,
# depmod is re-run on the staged tree so `modprobe` finds it.
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"

KERNEL=normal OUTF= EXTRAS=()
while [ $# -gt 0 ]; do
  case $1 in
    --kernel) KERNEL=$2; shift 2 ;;
    --out) OUTF=$2; shift 2 ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) [ -d "$1" ] || die "not a directory: $1"; EXTRAS+=("$(cd "$1" && pwd)"); shift ;;
  esac
done
case $KERNEL in
  normal) OUTF=${OUTF:-$OUT/rootfs.cpio.gz} ;;
  debug)  OUTF=${OUTF:-$OUT/rootfs-debug.cpio.gz} ;;
  none)   OUTF=${OUTF:-$OUT/rootfs.cpio.gz} ;;
  *) die "--kernel normal|debug|none" ;;
esac
BASE=$OUT/rootfs-base.cpio.gz
[ -f "$BASE" ] || die "$BASE missing: run scripts/build_rootfs.sh first"

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/chipsim-rootfs.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
cp -a "$BOOT_REPO_ROOT/boot/rootfs-overlay/." "$STAGE/"
if [ "$KERNEL" != none ]; then
  MODS=$OUT/modules/$KERNEL
  [ -d "$MODS/lib/modules" ] || die "$MODS missing: run scripts/build_linux.sh $KERNEL first"
  cp -a "$MODS/." "$STAGE/"
fi
for d in "${EXTRAS[@]}"; do cp -a "$d/." "$STAGE/"; done
# Refresh module dependency data if extras added modules.
for kdir in "$STAGE"/lib/modules/*/; do
  [ -d "$kdir" ] || continue
  depmod -b "$STAGE" "$(basename "$kdir")" 2>/dev/null || true
done

mkdir -p "$(dirname "$OUTF")"
cp "$BASE" "$OUTF.tmp"
(cd "$STAGE" && find . -mindepth 1 | LC_ALL=C sort | \
   cpio --quiet -o -H newc -R 0:0 | gzip -9n) >> "$OUTF.tmp"
mv "$OUTF.tmp" "$OUTF"
log "repack: $OUTF ($(du -h "$OUTF" | cut -f1)) = base + overlay + modules($KERNEL)${EXTRAS:+ + ${EXTRAS[*]}}"
