#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build, lint and test the ChipSim DMA RTL (rtl/).
#
#   scripts/build_rtl.sh            verilate + build, install to $CHIPSIM_WORK/out/rtl/
#   scripts/build_rtl.sh --lint     verilator --lint-only -Wall --assert on rtl/src (no build)
#   scripts/build_rtl.sh --test     lint, build, then run the unit tests and the vector smoke test
#   scripts/build_rtl.sh --clean    remove $CHIPSIM_WORK/build/rtl
#
# Outputs ($CHIPSIM_WORK, default ~/chipsim/work):
#   build/rtl/                      CMake + Verilator build tree
#   out/rtl/chipsim_rtl_vec         vector runner (docs/CONTRACT.md)
#   out/rtl/chipsim_rtl_test        unit-test driver
#
# Needs (Ubuntu 24.04 packages): verilator (5.020), cmake, ninja-build, g++, python3.
# ccache is used when present. No other packages.
# Parallelism: JOBS (default 3).
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
BUILD=$WORK/build/rtl
OUT=$WORK/out/rtl
JOBS=${JOBS:-3}

RTL_SV=(csdma_pkg.sv csdma_arbiter.sv csdma_axi_master.sv csdma_channel.sv csdma_regs.sv csdma_top.sv)

lint() {
  echo "== lint: verilator $(verilator --version | awk '{print $2}') --lint-only -Wall --assert"
  (cd "$REPO/rtl/src" && verilator --lint-only -Wall --assert --top-module csdma_top "${RTL_SV[@]}")
  echo "lint clean"
}

build() {
  local launcher=()
  command -v ccache >/dev/null && launcher=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
  local gen=()
  command -v ninja >/dev/null && gen=(-G Ninja)
  local plat=()
  # macOS/Homebrew: Verilator's FST writer needs <lz4.h>/-llz4, outside clang's default paths.
  if [ "$(uname -s)" = Darwin ] && command -v brew >/dev/null; then
    local hb; hb=$(brew --prefix)
    plat=(-DCMAKE_CXX_FLAGS="-I$hb/include" -DCMAKE_EXE_LINKER_FLAGS="-L$hb/lib")
  fi
  if [ ! -f "$BUILD/CMakeCache.txt" ]; then
    cmake -S "$REPO/rtl" -B "$BUILD" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release "${launcher[@]}" "${plat[@]}"
  fi
  cmake --build "$BUILD" -j "$JOBS"
  install -d "$OUT"
  install -m 755 "$BUILD/chipsim_rtl_vec" "$BUILD/chipsim_rtl_test" "$OUT/"
  echo "installed: $OUT/chipsim_rtl_vec $OUT/chipsim_rtl_test"
}

run_tests() {
  echo "== unit tests"
  "$OUT/chipsim_rtl_test"
  echo "== vector smoke test"
  python3 "$REPO/rtl/tests/vec_smoke.py" "$OUT/chipsim_rtl_vec" "$REPO/rtl/tests/vec"
}

case "${1:-}" in
  "")      build ;;
  --lint)  lint ;;
  --test)  lint; build; run_tests ;;
  --clean) rm -rf "$BUILD"; echo "removed $BUILD" ;;
  *)       echo "usage: $0 [--lint|--test|--clean]" >&2; exit 2 ;;
esac
