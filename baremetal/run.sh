#!/usr/bin/env bash
# Run the bare-metal test directly on QEMU (no TF-A/U-Boot): -kernel loads the ELF at
# 0x41000000 and starts it at EL2. The test powers the machine off through PSCI when done,
# so QEMU exits by itself; the timeout is only a safety net for a hang.
#
#   baremetal/run.sh [options] [-- extra qemu args]
#     --el1            boot without virtualization=on: entered at EL1, PSCI via HVC
#     --no-icount      let the virtual clock follow host time (see below)
#     --fault ARGS     run baremetal-fault.elf; ARGS are the QEMU fault-injection options,
#                      e.g. --fault "-global chipsim-dma.fault-kind=src -global chipsim-dma.fault-rate=5"
#     --elf FILE       ELF to run (default $CHIPSIM_WORK/out/baremetal/baremetal.elf)
#     --timeout SECS   default 60
# By default QEMU runs with -icount shift=0: virtual time advances with executed instructions
# (1 ns each), not host time, so a busy shared host cannot stall the vCPU for milliseconds while
# the DMA model's clock runs on. The abort and soft-reset tests race the engine on purpose and
# need that.
# Env: CHIPSIM_QEMU (default $CHIPSIM_WORK/out/qemu/bin/qemu-system-aarch64).
# Exit status: 0 if the last line is "CHIPSIM-BAREMETAL: PASS (...)", 1 otherwise.
set -euo pipefail

WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}
QEMU=${CHIPSIM_QEMU:-$WORK/out/qemu/bin/qemu-system-aarch64}
ELF=
MACHINE=virt,gic-version=3,virtualization=on
TIMEOUT=60
ICOUNT=(-icount shift=0)
FAULT=()
EXTRA=()

while [ $# -gt 0 ]; do
    case $1 in
        --el1) MACHINE=virt,gic-version=3; shift ;;
        --no-icount) ICOUNT=(); shift ;;
        --fault) read -r -a FAULT <<<"$2"; ELF=${ELF:-$WORK/out/baremetal/baremetal-fault.elf}; shift 2 ;;
        --elf) ELF=$2; shift 2 ;;
        --timeout) TIMEOUT=$2; shift 2 ;;
        -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
        --) shift; EXTRA+=("$@"); break ;;
        *) EXTRA+=("$1"); shift ;;
    esac
done
ELF=${ELF:-$WORK/out/baremetal/baremetal.elf}

[ -x "$QEMU" ] || { echo "run.sh: no QEMU at $QEMU (set CHIPSIM_QEMU)" >&2; exit 2; }
[ -f "$ELF" ] || { echo "run.sh: no $ELF (run scripts/build_baremetal.sh)" >&2; exit 2; }

LOG=$(mktemp)
trap 'rm -f "$LOG"' EXIT
set +e
timeout --foreground "$TIMEOUT" "$QEMU" -M "$MACHINE" -cpu cortex-a57 -m 1G -nographic \
    -no-reboot "${ICOUNT[@]}" -kernel "$ELF" "${FAULT[@]}" "${EXTRA[@]}" | tee "$LOG"
rc=${PIPESTATUS[0]}
set -e
[ "$rc" = 124 ] && echo "run.sh: QEMU killed after ${TIMEOUT}s (hang)" >&2
tail -n 1 "$LOG" | tr -d '\r' | grep -q '^CHIPSIM-BAREMETAL: PASS (' && exit 0
exit 1
