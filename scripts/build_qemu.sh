#!/usr/bin/env bash
# Build QEMU (aarch64-softmmu only) with the ChipSim DMA device.
#
# Packages beyond the base Ubuntu 24.04 list in docs/CONTRACT.md: none.
#
# Inputs (this repo):
#   scripts/versions.env       QEMU_REPO / QEMU_TAG pin
#   qemu/hw/, qemu/include/,   new source files, copied into the QEMU tree as-is
#   qemu/tests/qtest/
#   qemu/patches/*.patch       edits to existing QEMU files, applied in name order
#
# Outputs ($CHIPSIM_WORK, default ~/chipsim/work):
#   src/qemu                       pristine shallow clone at QEMU_TAG + our device
#   build/qemu                     meson/ninja build tree
#   out/qemu/bin/qemu-system-aarch64   installed binary (+ out/qemu/share/qemu firmware blobs)
#   out/qemu/tests/chipsim-dma-test    qtest binary for the device
#
# Idempotent. A re-run after editing only device sources is an incremental
# ninja build: files are copied only when their content changed, and the tree
# is reset and re-patched only when the patch series itself changed.
#
# Usage: scripts/build_qemu.sh [-j N]   (default -j3; the build host is shared)
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=versions.env
source "$REPO/scripts/versions.env"

WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
SRC=$WORK/src/qemu
BUILD=$WORK/build/qemu
OUT=$WORK/out/qemu
JOBS=3
[ "${1:-}" = "-j" ] && JOBS=$2

log() { printf '[build_qemu] %s\n' "$*"; }

# One build at a time: a second run must not reset and re-patch the tree
# under a ninja that is still compiling it.
mkdir -p "$WORK"
exec 8>"$WORK/.build_qemu.lock"
flock 8

# 1. Pristine source at the pinned tag (shallow).
if [ ! -d "$SRC/.git" ]; then
    log "cloning $QEMU_REPO $QEMU_TAG"
    mkdir -p "$(dirname "$SRC")"
    git -c advice.detachedHead=false clone -q --depth 1 --branch "$QEMU_TAG" \
        "$QEMU_REPO" "$SRC"
fi
have_tag=$(git -C "$SRC" describe --tags --exact-match 2>/dev/null || true)
if [ "$have_tag" != "$QEMU_TAG" ]; then
    log "re-pinning $SRC from '${have_tag:-?}' to $QEMU_TAG"
    git -C "$SRC" fetch -q --depth 1 origin tag "$QEMU_TAG"
    git -C "$SRC" checkout -q -f "$QEMU_TAG"
    rm -f "$SRC/.chipsim-patches"
fi

# 2. Patch series. The stamp holds a hash of every patch; when it changes the
#    tree goes back to the tag (git only rewrites files that differ, so
#    untouched files keep their mtimes) and the whole series is re-applied.
shopt -s nullglob
patches=("$REPO"/qemu/patches/*.patch)
want=$(cat /dev/null "${patches[@]}" | sha256sum | cut -d' ' -f1)
have=$(cat "$SRC/.chipsim-patches" 2>/dev/null || true)
if [ "$want" != "$have" ]; then
    log "applying ${#patches[@]} patch(es)"
    git -C "$SRC" reset -q --hard "$QEMU_TAG"
    git -C "$SRC" clean -q -fd -e /.chipsim-patches
    for p in "${patches[@]}"; do
        git -C "$SRC" apply --whitespace=nowarn "$p"
    done
    echo "$want" > "$SRC/.chipsim-patches"
fi

# 3. New files (device model, header, qtest) plus the generated register
#    header, which stays the single source of offsets and field values.
#    Copy only on content change so ninja rebuilds just what was edited.
install_if_changed() { # $1 = source, $2 = path inside the QEMU tree
    if ! cmp -s "$1" "$SRC/$2"; then
        log "update $2"
        mkdir -p "$(dirname "$SRC/$2")"
        cp "$1" "$SRC/$2"
    fi
}
install_if_changed "$REPO/include/chipsim_dma_regs.h" include/hw/dma/chipsim_dma_regs.h
for d in hw include tests/qtest; do
    [ -d "$REPO/qemu/$d" ] || continue
    (cd "$REPO/qemu" && find "$d" -type f -name '*.[ch]')
done | while read -r f; do
    install_if_changed "$REPO/qemu/$f" "$f"
done

# 4. Configure once (meson re-runs itself when a meson.build changes).
#    Meson picks up ccache from PATH on its own.
if [ ! -f "$BUILD/build.ninja" ]; then
    log "configuring"
    mkdir -p "$BUILD"
    (cd "$BUILD" && "$SRC/configure" \
        --prefix="$OUT" \
        --target-list=aarch64-softmmu \
        --enable-fdt=system --enable-slirp \
        --disable-docs --disable-tools --disable-guest-agent \
        --disable-gtk --disable-sdl --disable-vnc --disable-opengl \
        --disable-spice --disable-curses --disable-xen --disable-gio \
        --disable-libusb --disable-usb-redir --disable-smartcard \
        --disable-alsa --disable-pa --disable-pipewire --disable-jack \
        --disable-oss --disable-sndio --disable-dbus-display)
fi

# 5. Build and install the emulator and the device qtest.
log "building (-j$JOBS)"
nice -n 10 ninja -C "$BUILD" -j "$JOBS" qemu-system-aarch64 tests/qtest/chipsim-dma-test
nice -n 10 ninja -C "$BUILD" -j "$JOBS" install >/dev/null
mkdir -p "$OUT/tests"
cp "$BUILD/tests/qtest/chipsim-dma-test" "$OUT/tests/"
log "done: $OUT/bin/qemu-system-aarch64"
