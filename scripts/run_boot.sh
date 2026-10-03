#!/usr/bin/env bash
# Boot the ChipSim virtual platform headless: TF-A BL1 -> BL2 -> BL31 -> U-Boot -> payload.
#
#   scripts/run_boot.sh [linux|baremetal] [options] [-- | extra qemu args...]
#
# Payloads (default linux):
#   linux       U-Boot runs boot-linux.scr: booti Image + initramfs, serial console ttyAMA0
#   baremetal   U-Boot runs boot-baremetal.scr: go 0x41000000 (entered at EL2, MMU/caches off);
#               adds `-icount shift=0` (deterministic virtual time) unless --no-icount / own -icount
# Options:
#   --qemu PATH        QEMU binary. Default: $CHIPSIM_QEMU, else $CHIPSIM_WORK/out/qemu/bin/
#                      qemu-system-aarch64 (ChipSim build with the DMA device), else the distro
#                      /usr/bin/qemu-system-aarch64.
#   --kernel normal|debug   which kernel build: Image + rootfs.cpio.gz, or Image.debug +
#                      rootfs-debug.cpio.gz (default normal)
#   --image FILE       Linux Image to boot (overrides --kernel)
#   --initrd FILE      initramfs (gzipped cpio, e.g. from scripts/repack_rootfs.sh)
#   --append "ARGS"    extra kernel command line (appended after console=ttyAMA0 earlycon=...)
#   --bin FILE         bare-metal binary (default $CHIPSIM_WORK/out/baremetal/chipsim_bm.bin)
#   --script FILE      a custom U-Boot script (.cmd text, compiled here) instead of the stock one
#   --no-icount        baremetal only: do not add the default `-icount shift=0`
#   --dry-run          print the QEMU command line and exit
# Anything else is passed to QEMU verbatim (e.g. -icount shift=0, -d guest_errors, -s -S).
# Env: CHIPSIM_CPU (cortex-a57), CHIPSIM_SMP (2), CHIPSIM_MEM (1024, MiB).
#
# Memory map (boot/README.md): DTB 0x40000000, script 0x40C00000, bare metal 0x41000000,
# Image 0x42000000, initrd 0x48000000, U-Boot (BL33 load) 0x60000000.
#
# The console is on stdio (-nographic). QEMU exits when the guest powers off or reboots
# (-no-reboot). Ctrl-A x quits interactively. For scripted runs with timestamps and
# expect/send, wrap with boot/tools/stamp_log.py (see docs/BOOT.md).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CHIPSIM_WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
OUT=$CHIPSIM_WORK/out
CACHE=$CHIPSIM_WORK/build/run_boot
die() { echo "run_boot: $*" >&2; exit 1; }

MODE=linux
case "${1:-}" in linux|baremetal) MODE=$1; shift ;; esac
QEMU=${CHIPSIM_QEMU:-}
KVAR=normal IMAGE= INITRD= APPEND= BIN= SCRIPT= DRY=0 ICOUNT=1 EXTRA=()
while [ $# -gt 0 ]; do
  case $1 in
    --qemu) QEMU=$2; shift 2 ;;
    --kernel) KVAR=$2; shift 2 ;;
    --image) IMAGE=$2; shift 2 ;;
    --initrd) INITRD=$2; shift 2 ;;
    --append) APPEND=$2; shift 2 ;;
    --bin) BIN=$2; shift 2 ;;
    --script) SCRIPT=$2; shift 2 ;;
    --dry-run) DRY=1; shift ;;
    --no-icount) ICOUNT=0; shift ;;
    -h|--help) awk 'NR>1 && /^#/ {print; next} NR>1 {exit}' "$0"; exit 0 ;;
    --) shift; EXTRA+=("$@"); break ;;
    *) EXTRA+=("$1"); shift ;;
  esac
done

if [ -z "$QEMU" ]; then
  if [ -x "$OUT/qemu/bin/qemu-system-aarch64" ]; then QEMU=$OUT/qemu/bin/qemu-system-aarch64
  else QEMU=/usr/bin/qemu-system-aarch64; fi
fi
[ -x "$QEMU" ] || die "QEMU not found: $QEMU"
FLASH=$OUT/flash.bin
[ -f "$FLASH" ] || die "$FLASH missing: run scripts/build_tfa.sh"
mkdir -p "$CACHE"

MKIMAGE=$(command -v mkimage || echo "$CHIPSIM_WORK/build/u-boot/tools/mkimage")
[ -x "$MKIMAGE" ] || die "mkimage not found (apt-get install u-boot-tools)"

# compile_script <cmd-file> <prefix-text> -> prints path of the .scr
compile_script() {
  local src=$1 pre=$2 tmp
  tmp=$(mktemp "$CACHE/script.XXXXXX")
  { printf '%s\n' "$pre"; cat "$src"; } > "$tmp.cmd"
  "$MKIMAGE" -A arm64 -O linux -T script -C none -n "chipsim run" -d "$tmp.cmd" "$tmp.scr" >/dev/null
  rm -f "$tmp" "$tmp.cmd"
  echo "$tmp.scr"
}
CLEAN=()
trap 'rm -f "${CLEAN[@]}"' EXIT

LOADERS=()
loader() { LOADERS+=(-device "loader,file=$1,addr=$2,force-raw=on"); }
size() { stat -c %s "$1"; }

case $MODE in
linux)
  case $KVAR in
    normal) IMAGE=${IMAGE:-$OUT/Image};       INITRD=${INITRD:-$OUT/rootfs.cpio.gz} ;;
    debug)  IMAGE=${IMAGE:-$OUT/Image.debug}; INITRD=${INITRD:-$OUT/rootfs-debug.cpio.gz} ;;
    *) die "--kernel normal|debug" ;;
  esac
  [ -f "$IMAGE" ] || die "kernel image missing: $IMAGE (scripts/build_linux.sh $KVAR)"
  [ -f "$INITRD" ] || die "initramfs missing: $INITRD (scripts/build_rootfs.sh / repack_rootfs.sh)"
  # The kernel needs Image header image_size (incl. BSS) bytes from 0x42000000; must end below
  # the initrd at 0x48000000.
  ISZ=$(od -An -t u8 -j 16 -N 8 "$IMAGE" | tr -d ' ')
  [ "$ISZ" -le $((0x48000000 - 0x42000000)) ] || die "Image needs $ISZ bytes: overlaps initrd at 0x48000000"
  # booti needs the initrd size: wrap it as a legacy U-Boot ramdisk image (cached).
  UIMG=$CACHE/$(echo "$INITRD" | sha1sum | cut -c1-12)-$(basename "$INITRD").uimg
  if [ ! -f "$UIMG" ] || [ "$INITRD" -nt "$UIMG" ]; then
    "$MKIMAGE" -A arm64 -O linux -T ramdisk -C none -n chipsim-initramfs -d "$INITRD" "$UIMG.tmp" >/dev/null
    mv "$UIMG.tmp" "$UIMG"
  fi
  [ "$(size "$UIMG")" -le $((0x5FE00000 - 0x48000000)) ] || die "initrd too large"
  SRCCMD=${SCRIPT:-$ROOT/boot/uboot/linux.cmd}
  if [ -n "$SCRIPT" ] || [ -n "$APPEND" ]; then
    SCR=$(compile_script "$SRCCMD" "setenv chipsim_bootargs '${APPEND//\'/}'"); CLEAN+=("$SCR")
  else
    SCR=$OUT/boot-linux.scr
  fi
  loader "$IMAGE" 0x42000000
  loader "$UIMG" 0x48000000
  ;;
baremetal)
  BIN=${BIN:-$OUT/baremetal/chipsim_bm.bin}
  [ -f "$BIN" ] || die "bare-metal binary missing: $BIN (pass --bin FILE)"
  [ "$(size "$BIN")" -le $((0x42000000 - 0x41000000)) ] || die "bare-metal binary > 16 MiB"
  if [ -n "$SCRIPT" ]; then SCR=$(compile_script "$SCRIPT" ""); CLEAN+=("$SCR")
  else SCR=$OUT/boot-baremetal.scr; fi
  loader "$BIN" 0x41000000
  # The bare-metal DMA tests race the engine in virtual time: make guest time deterministic
  # (instruction counting) unless the caller passed its own -icount or --no-icount.
  if [ "$ICOUNT" = 1 ] && [[ " ${EXTRA[*]} " != *" -icount "* ]]; then EXTRA+=(-icount shift=0); fi
  ;;
esac
[ -f "$SCR" ] || die "$SCR missing: run scripts/build_uboot.sh"
loader "$SCR" 0x40c00000

CMD=("$QEMU" -machine virt,secure=on,virtualization=on,gic-version=3 -cpu "${CHIPSIM_CPU:-cortex-a57}"
     -smp "${CHIPSIM_SMP:-2}" -m "${CHIPSIM_MEM:-1024}" -nographic -no-reboot
     -bios "$FLASH" "${LOADERS[@]}" "${EXTRA[@]}")
echo "run_boot: ${CMD[*]}" >&2
[ "$DRY" = 1 ] && exit 0
# Not exec: the EXIT trap must remove temporary scripts after QEMU ends.
"${CMD[@]}"
