#!/usr/bin/env bash
# Build Trusted Firmware-A for QEMU virt (PLAT=qemu, GICv3) with U-Boot as BL33.
#
#   scripts/build_tfa.sh
#
# Runs scripts/build_uboot.sh first (idempotent) because u-boot.bin goes into the FIP.
# Build: release, LOG_LEVEL=40 (INFO: each BL prints what it loads, where, and the SPSR it
#        hands over, which docs/BOOT.md uses to show the exception level of every stage).
# Packages: none beyond docs/CONTRACT.md.
# Outputs ($CHIPSIM_WORK/out):
#   flash.bin   bl1.bin at offset 0 + fip.bin at 256 KiB: pass with `-bios flash.bin`
#   bl1.bin, fip.bin, bl2.bin, bl31.bin   individual images (for reference / debugging)
# Build tree: $CHIPSIM_WORK/build/tf-a. Log: $CHIPSIM_WORK/build/logs/tf-a.log
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"

"$BOOT_REPO_ROOT/scripts/build_uboot.sh"

LOG=$LOGS/tf-a.log
exec > >(tee "$LOG") 2>&1
fetch tf-a "$TFA_REPO" "$TFA_TAG"
TB=$BUILD/tf-a
T0=$(date +%s)
# TF-A uses CROSS_COMPILE for cc/ld/objcopy; ccache via CC is not supported cleanly, so no ccache.
$NICE make -C "$SRC/tf-a" BUILD_BASE="$TB" -j"$JOBS" \
  CROSS_COMPILE="$CROSS_COMPILE" PLAT=qemu QEMU_USE_GIC_DRIVER=QEMU_GICV3 \
  DEBUG=0 LOG_LEVEL=40 BL33="$OUT/u-boot.bin" all fip
R=$TB/qemu/release
for f in bl1.bin bl2.bin bl31.bin fip.bin; do cp "$R/$f" "$OUT/$f"; done
# Flash image as in docs/plat/qemu.rst: BL1 at 0, FIP at 64 * 4 KiB (PLAT_QEMU_FIP_BASE).
rm -f "$OUT/flash.bin.tmp"
dd if="$R/bl1.bin" of="$OUT/flash.bin.tmp" bs=4096 conv=notrunc status=none
dd if="$R/fip.bin" of="$OUT/flash.bin.tmp" seek=64 bs=4096 conv=notrunc status=none
mv "$OUT/flash.bin.tmp" "$OUT/flash.bin"
log "tf-a: built in $(( $(date +%s) - T0 ))s: $OUT/flash.bin"
