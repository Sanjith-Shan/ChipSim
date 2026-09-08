#!/usr/bin/env bash
# Build the SystemC TLM-2.0 models of the ChipSim DMA engine (LT and AT), their
# CTest suite, and the vector runner.
#
# Packages beyond the base Ubuntu 24.04 list in docs/CONTRACT.md: none
# (needs build-essential, cmake, ninja-build, python3; ccache is used when present).
#
# Inputs (this repo):
#   scripts/versions.env      SYSTEMC_REPO / SYSTEMC_TAG pin (Accellera SystemC 3.x)
#   systemc/                  models, tests, runner (CMake project)
#   include/chipsim_dma_regs.h  generated register header
#
# Outputs ($CHIPSIM_WORK, default ~/chipsim/work):
#   src/systemc                       pristine shallow clone of Accellera SystemC at SYSTEMC_TAG
#   build/systemc-lib                 CMake build tree of the SystemC library (static, C++17)
#   out/systemc/sdk                   installed SystemC headers + libsystemc.a + CMake package
#   build/systemc                     Ninja build tree of our models and tests
#   out/systemc/chipsim_sc_vec        the vector runner (docs/CONTRACT.md "Runner command line")
#
# Idempotent: the library is rebuilt only when the pinned tag changes (stamp file in
# out/systemc/sdk); our tree is an incremental Ninja build.
#
# Usage: scripts/build_systemc.sh [-j N] [--test]   (default -j3; the build host is shared)
#        --test also runs the CTest suite after building.
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=versions.env
source "$REPO/scripts/versions.env"

WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
SRC=$WORK/src/systemc
LIB_BUILD=$WORK/build/systemc-lib
SDK=$WORK/out/systemc/sdk
BUILD=$WORK/build/systemc
OUT=$WORK/out/systemc
JOBS=3
RUN_TESTS=0
while [ $# -gt 0 ]; do
    case "$1" in
        -j) JOBS=$2; shift 2 ;;
        --test) RUN_TESTS=1; shift ;;
        *) echo "usage: $0 [-j N] [--test]" >&2; exit 2 ;;
    esac
done

log() { printf '[build_systemc] %s\n' "$*"; }

launcher=()
if command -v ccache >/dev/null; then
    launcher=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache)
fi

# 1. Pristine SystemC source at the pinned tag (shallow).
if [ ! -d "$SRC/.git" ]; then
    log "cloning $SYSTEMC_REPO $SYSTEMC_TAG"
    mkdir -p "$(dirname "$SRC")"
    git -c advice.detachedHead=false clone -q --depth 1 --branch "$SYSTEMC_TAG" \
        "$SYSTEMC_REPO" "$SRC"
fi
have_tag=$(git -C "$SRC" describe --tags --exact-match 2>/dev/null || true)
if [ "$have_tag" != "$SYSTEMC_TAG" ]; then
    log "re-pinning $SRC from '${have_tag:-?}' to $SYSTEMC_TAG"
    git -C "$SRC" fetch -q --depth 1 origin tag "$SYSTEMC_TAG"
    git -C "$SRC" checkout -q -f "$SYSTEMC_TAG"
fi

# 2. The library: static, C++17, installed into out/systemc/sdk. Skipped when the
#    stamp says this tag is already installed.
if [ "$(cat "$SDK/.chipsim-tag" 2>/dev/null || true)" != "$SYSTEMC_TAG" ]; then
    log "building SystemC $SYSTEMC_TAG (-j$JOBS)"
    rm -rf "$LIB_BUILD" "$SDK"
    cmake -S "$SRC" -B "$LIB_BUILD" -G Ninja "${launcher[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_STANDARD=17 \
        -DBUILD_SHARED_LIBS=OFF \
        -DENABLE_EXAMPLES=OFF \
        -DCMAKE_INSTALL_PREFIX="$SDK" >/dev/null
    nice -n 10 cmake --build "$LIB_BUILD" -j "$JOBS"
    cmake --install "$LIB_BUILD" >/dev/null
    echo "$SYSTEMC_TAG" > "$SDK/.chipsim-tag"
fi

# 3. Our models, tests and runner (out of tree).
if [ ! -f "$BUILD/build.ninja" ]; then
    log "configuring models"
    cmake -S "$REPO/systemc" -B "$BUILD" -G Ninja "${launcher[@]}" \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_PREFIX_PATH="$SDK" \
        -DCHIPSIM_INCLUDE_DIR="$REPO/include" >/dev/null
fi
log "building models (-j$JOBS)"
nice -n 10 cmake --build "$BUILD" -j "$JOBS"

mkdir -p "$OUT"
cp "$BUILD/chipsim_sc_vec" "$OUT/chipsim_sc_vec"
log "done: $OUT/chipsim_sc_vec"

if [ "$RUN_TESTS" = 1 ]; then
    log "running CTest"
    (cd "$BUILD" && nice -n 10 ctest -j "$JOBS" --output-on-failure)
fi
