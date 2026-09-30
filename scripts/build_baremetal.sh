#!/usr/bin/env bash
# Build the bare-metal DMA test (baremetal/) with the AArch64 cross compiler.
#
# Packages beyond the base Ubuntu 24.04 list in docs/CONTRACT.md: gcc-aarch64-linux-gnu, make.
#
# Inputs (this repo):  baremetal/*, include/chipsim_dma_regs.h
# Outputs ($CHIPSIM_WORK, default ~/chipsim/work):
#   build/baremetal/                       objects (out of tree)
#   out/baremetal/baremetal.elf, .bin      standard suite, linked at 0x41000000
#   out/baremetal/baremetal-fault.elf, .bin   fault-recovery mode (for QEMU fault injection)
#   out/baremetal/chipsim_bm.bin           alias of baremetal.bin, the name scripts/run_boot.sh loads
#
# Idempotent: make rebuilds only what changed.
# Usage: scripts/build_baremetal.sh [clean]
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
BUILD=$WORK/build/baremetal
OUT=$WORK/out/baremetal

log() { printf '[build_baremetal] %s\n' "$*"; }

if [ "${1:-}" = clean ]; then
    rm -rf "$BUILD" "$OUT"
    log "cleaned"
    exit 0
fi

command -v aarch64-linux-gnu-gcc >/dev/null || {
    echo "aarch64-linux-gnu-gcc not found: apt-get install gcc-aarch64-linux-gnu" >&2
    exit 1
}

mkdir -p "$BUILD" "$OUT"
nice -n 10 make -s -C "$REPO/baremetal" O="$BUILD" -j2 all

for f in baremetal.elf baremetal.bin baremetal-fault.elf baremetal-fault.bin; do
    cp -p "$BUILD/$f" "$OUT/$f"
done
ln -sf baremetal.bin "$OUT/chipsim_bm.bin"
log "built $(stat -c %s "$OUT/baremetal.bin") bytes -> $OUT/baremetal.{elf,bin} (+ baremetal-fault.*)"
