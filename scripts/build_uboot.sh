#!/usr/bin/env bash
# Build U-Boot (BL33 for TF-A on QEMU virt) and compile the ChipSim boot scripts.
#
#   scripts/build_uboot.sh
#
# Config: qemu_arm64_defconfig + boot/uboot/chipsim.config (bootcmd = "source 0x40c00000").
# Packages: none beyond docs/CONTRACT.md (libgnutls28-dev uuid-dev python3-dev swig
#           python3-pyelftools libssl-dev u-boot-tools).
# Outputs:
#   $CHIPSIM_WORK/out/u-boot.bin              BL33 payload (packed into the FIP by build_tfa.sh)
#   $CHIPSIM_WORK/out/boot-linux.scr          mkimage'd boot/uboot/linux.cmd
#   $CHIPSIM_WORK/out/boot-baremetal.scr      mkimage'd boot/uboot/baremetal.cmd
# Build tree: $CHIPSIM_WORK/build/u-boot. Log: $CHIPSIM_WORK/build/logs/u-boot.log
set -euo pipefail
. "$(dirname "$0")/../boot/lib.sh"
LOG=$LOGS/u-boot.log
exec > >(tee "$LOG") 2>&1

fetch u-boot "$UBOOT_REPO" "$UBOOT_TAG"
UB=$BUILD/u-boot
FRAG=$BOOT_REPO_ROOT/boot/uboot/chipsim.config
mkdir -p "$UB"
UMAKE=($NICE make -C "$SRC/u-boot" O="$UB" CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS")
[ -n "$CCACHE" ] && UMAKE+=(CC="ccache ${CROSS_COMPILE}gcc")

STAMP=$( (echo "$UBOOT_TAG"; cat "$FRAG") | sha256sum | cut -c1-16)
if [ ! -f "$UB/.config" ] || [ "$(cat "$UB/.chipsim-config-stamp" 2>/dev/null)" != "$STAMP" ]; then
  log "u-boot: configuring qemu_arm64_defconfig + chipsim.config"
  "${UMAKE[@]}" qemu_arm64_defconfig
  (cd "$UB" && "$SRC/u-boot/scripts/kconfig/merge_config.sh" -m -O "$UB" .config "$FRAG")
  "${UMAKE[@]}" olddefconfig
  grep -E '^CONFIG_BOOTCOMMAND=' "$UB/.config"
  echo "$STAMP" > "$UB/.chipsim-config-stamp"
fi
T0=$(date +%s)
"${UMAKE[@]}" all
cp "$UB/u-boot.bin" "$OUT/u-boot.bin"
log "u-boot: built in $(( $(date +%s) - T0 ))s: $OUT/u-boot.bin"

MKIMAGE=$(command -v mkimage || echo "$UB/tools/mkimage")
for s in linux baremetal; do
  "$MKIMAGE" -A arm64 -O linux -T script -C none -n "chipsim $s" \
    -d "$BOOT_REPO_ROOT/boot/uboot/$s.cmd" "$OUT/boot-$s.scr" >/dev/null
  log "u-boot: $OUT/boot-$s.scr"
done

# el_probe.bin: tiny bare-metal binary to check the baremetal path (EL, MMU state) end to end.
P=$BUILD/el_probe; mkdir -p "$P"
"${CROSS_COMPILE}gcc" -nostdlib -static -Wl,-Ttext=0x41000000 -Wl,--build-id=none \
  -o "$P/el_probe.elf" "$BOOT_REPO_ROOT/boot/tools/el_probe.S"
"${CROSS_COMPILE}objcopy" -O binary "$P/el_probe.elf" "$OUT/el_probe.bin"
log "u-boot: $OUT/el_probe.bin"
