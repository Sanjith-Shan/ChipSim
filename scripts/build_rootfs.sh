#!/usr/bin/env bash
# Build the minimal Buildroot rootfs (BusyBox init + kmod), then pack the boot initramfs.
#
#   scripts/build_rootfs.sh
#
# Config: boot/buildroot/chipsim_defconfig (aarch64, Bootlin prebuilt glibc toolchain, so no
#         toolchain build). Downloads are cached in $CHIPSIM_WORK/dl/buildroot.
# Packages: none beyond docs/CONTRACT.md (Buildroot needs make gcc g++ patch perl python3 rsync
#           cpio unzip bc file wget, all in build-essential + the CONTRACT list).
# Outputs:
#   $CHIPSIM_WORK/build/buildroot/images/rootfs.cpio   pristine Buildroot base (uncompressed)
#   $CHIPSIM_WORK/out/rootfs-base.cpio.gz               that base, gzipped
#   $CHIPSIM_WORK/out/rootfs.cpio.gz                    base + boot/rootfs-overlay + normal kernel
#                                                       modules (via scripts/repack_rootfs.sh)
# Log: $CHIPSIM_WORK/build/logs/buildroot.log
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"
LOG=$LOGS/buildroot.log
exec > >(tee "$LOG") 2>&1

fetch buildroot "$BUILDROOT_REPO" "$BUILDROOT_TAG"
BR=$BUILD/buildroot
DEFCONFIG=$BOOT_REPO_ROOT/boot/buildroot/chipsim_defconfig
export BR2_DL_DIR=$CHIPSIM_WORK/dl/buildroot
mkdir -p "$BR" "$BR2_DL_DIR"
# Buildroot refuses some host env vars; clear the cross-compile ones we export elsewhere.
unset CROSS_COMPILE ARCH PERL_MM_OPT
# Buildroot rejects a PATH containing spaces (WSL appends Windows dirs like "Program Files").
PATH=$(printf '%s' "$PATH" | tr ':' '\n' | grep -v '[[:space:]]' | grep -v '^/mnt/' | paste -sd: -)
export PATH
BRMAKE=($NICE make -C "$SRC/buildroot" O="$BR" BR2_JLEVEL="$JOBS" BR2_CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache}")

STAMP=$( (echo "$BUILDROOT_TAG"; cat "$DEFCONFIG") | sha256sum | cut -c1-16)
if [ "$(cat "$BR/.chipsim-stamp" 2>/dev/null)" != "$STAMP" ] || [ ! -f "$BR/images/rootfs.cpio" ]; then
  T0=$(date +%s)
  "${BRMAKE[@]}" BR2_DEFCONFIG="$DEFCONFIG" defconfig
  "${BRMAKE[@]}"
  echo "$STAMP" > "$BR/.chipsim-stamp"
  log "buildroot: built in $(( $(date +%s) - T0 ))s"
else
  log "buildroot: up to date"
fi
gzip -9n -c "$BR/images/rootfs.cpio" > "$OUT/rootfs-base.cpio.gz.tmp"
mv "$OUT/rootfs-base.cpio.gz.tmp" "$OUT/rootfs-base.cpio.gz"

if [ -d "$OUT/modules/normal" ]; then
  "$BOOT_REPO_ROOT/scripts/repack_rootfs.sh" --kernel normal --out "$OUT/rootfs.cpio.gz"
else
  log "buildroot: no kernel modules yet (run scripts/build_linux.sh); packing without them"
  "$BOOT_REPO_ROOT/scripts/repack_rootfs.sh" --kernel none --out "$OUT/rootfs.cpio.gz"
fi
