#!/usr/bin/env bash
# Build the arm64 Linux kernel for the ChipSim virt platform.
#
#   scripts/build_linux.sh [normal|debug]      (default: normal)
#
# Config: arch/arm64 defconfig + boot/linux/chipsim.config (trimmed for QEMU virt + dmaengine),
#         plus boot/linux/debug.config for the "debug" variant (KASAN, lockdep, DMA-API debug).
# Packages: none beyond the Ubuntu 24.04 list in docs/CONTRACT.md
#           (gcc-aarch64-linux-gnu flex bison bc libssl-dev libelf-dev dwarves ccache).
#
# Build trees (kept; modules_prepare'd, so out-of-tree modules build against them):
#   $CHIPSIM_WORK/build/linux          normal kernel  (KDIR for driver/)
#   $CHIPSIM_WORK/build/linux-debug    debug kernel
# Outputs:
#   $CHIPSIM_WORK/out/Image            normal kernel image      ($OUT/Image.debug for debug)
#   $CHIPSIM_WORK/out/modules/<variant>/lib/modules/<kver>/   stripped in-tree modules (dmatest.ko)
#   $CHIPSIM_WORK/out/linux-<variant>.config                  the resolved .config
# Log: $CHIPSIM_WORK/build/logs/linux-<variant>.log
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"

VARIANT=${1:-normal}
case $VARIANT in
  normal) KB=$BUILD/linux;       IMG=$OUT/Image;       FRAGS=(chipsim.config) ;;
  debug)  KB=$BUILD/linux-debug; IMG=$OUT/Image.debug; FRAGS=(chipsim.config debug.config) ;;
  *) die "usage: $0 [normal|debug]" ;;
esac
LOG=$LOGS/linux-$VARIANT.log
exec > >(tee "$LOG") 2>&1

fetch linux "$LINUX_REPO" "$LINUX_TAG"
KSRC=$SRC/linux
mkdir -p "$KB"

KMAKE=($NICE make -C "$KSRC" O="$KB" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS")
[ -n "$CCACHE" ] && KMAKE+=(CC="ccache ${CROSS_COMPILE}gcc")

# Reconfigure only when the inputs changed (keeps rebuilds incremental and idempotent).
# First fragment: every SoC platform symbol (config ARCH_* in Kconfig.platforms) off. QEMU virt
# needs none of them, and the SoC drivers that depend on them drop out with them.
PLAT_FRAG=$KB/.chipsim-platforms-off.config
sed -n 's/^config \(ARCH_[A-Z0-9_]*\)$/# CONFIG_\1 is not set/p' "$KSRC/arch/arm64/Kconfig.platforms" > "$PLAT_FRAG"
FRAG_PATHS=("$PLAT_FRAG")
for f in "${FRAGS[@]}"; do FRAG_PATHS+=("$BOOT_REPO_ROOT/boot/linux/$f"); done
STAMP=$( (echo "$LINUX_TAG"; cat "${FRAG_PATHS[@]}") | sha256sum | cut -c1-16)
if [ ! -f "$KB/.config" ] || [ "$(cat "$KB/.chipsim-config-stamp" 2>/dev/null)" != "$STAMP" ]; then
  log "linux[$VARIANT]: configuring (defconfig + ${FRAGS[*]})"
  "${KMAKE[@]}" defconfig
  # merge_config.sh -m merges fragments into .config; olddefconfig resolves dependencies.
  (cd "$KB" && ARCH=arm64 "$KSRC/scripts/kconfig/merge_config.sh" -m -O "$KB" .config "${FRAG_PATHS[@]}")
  "${KMAKE[@]}" olddefconfig
  # Report fragment symbols that did not survive (selected by something else, missing deps,
  # removed upstream): visible in the log. Later fragments override earlier ones.
  declare -A WANT=()
  while read -r line; do
    WANT[$(echo "$line" | grep -oE 'CONFIG_[A-Z0-9_]+')]=$line
  done < <(grep -hE '^(CONFIG_[A-Z0-9_]+=.*|# CONFIG_[A-Z0-9_]+ is not set)' "${FRAG_PATHS[@]}")
  for sym in "${!WANT[@]}"; do
    line=${WANT[$sym]}
    grep -qxF "$line" "$KB/.config" && continue
    # "is not set" requests are satisfied when the symbol is absent altogether.
    if [[ $line == "# "* ]] && ! grep -q "^$sym=" "$KB/.config"; then continue; fi
    echo "linux[$VARIANT]: NOTE fragment value not applied: $line  (got: $(grep -E "^$sym=|^# $sym is" "$KB/.config" || echo absent))"
  done
  echo "$STAMP" > "$KB/.chipsim-config-stamp"
fi

log "linux[$VARIANT]: building Image + modules (-j$JOBS)"
T0=$(date +%s)
"${KMAKE[@]}" Image modules
"${KMAKE[@]}" modules_prepare
KVER=$(cat "$KB/include/config/kernel.release")
rm -rf "$OUT/modules/$VARIANT"
"${KMAKE[@]}" modules_install INSTALL_MOD_PATH="$OUT/modules/$VARIANT" INSTALL_MOD_STRIP=1 >/dev/null
rm -f "$OUT/modules/$VARIANT/lib/modules/$KVER/build" "$OUT/modules/$VARIANT/lib/modules/$KVER/source"
cp "$KB/arch/arm64/boot/Image" "$IMG.tmp" && mv "$IMG.tmp" "$IMG"
cp "$KB/.config" "$OUT/linux-$VARIANT.config"
log "linux[$VARIANT]: done in $(( $(date +%s) - T0 ))s: $IMG ($(du -h "$IMG" | cut -f1)), kernel $KVER, KDIR=$KB"
