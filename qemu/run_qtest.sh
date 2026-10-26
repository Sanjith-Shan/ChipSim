#!/usr/bin/env bash
# Run the chipsim-dma qtest suite (built by scripts/build_qemu.sh).
# Extra arguments go to the GLib test runner, e.g. -p /aarch64/chipsim-dma/abort or --tap.
set -euo pipefail
OUT=${CHIPSIM_WORK:-$HOME/chipsim/work}/out/qemu
export QTEST_QEMU_BINARY=$OUT/bin/qemu-system-aarch64
exec "$OUT/tests/chipsim-dma-test" "$@"
