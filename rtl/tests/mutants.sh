#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Mutation check: build the RTL with one deliberate bug at a time (in a scratch copy) and
# confirm that the unit tests or the SVA catch it. Slow (one full build per mutant).
#   rtl/tests/mutants.sh            run all mutants
# Uses $CHIPSIM_WORK/build/rtl-mutants; prints one line per mutant: CAUGHT or MISSED.
set -uo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${CHIPSIM_WORK:-$HOME/chipsim/work}/build/rtl-mutants
JOBS=${JOBS:-3}

# name @ file @ sed expression @ test filter
MUTANTS=(
  "chunk ignores dst 4K room@csdma_channel.sv@s/page_room = (src_room < dst_room) ? src_room : dst_room;/page_room = src_room;/@chunking_4k"
  "decode one cycle long@csdma_channel.sv@s/dec_d   = DEC_W'(T_DEC - 1);/dec_d   = DEC_W'(T_DEC);/@single_transfer"
  "arbiter pointer never moves@csdma_arbiter.sv@s/else if (accept \&\& gnt_valid) ptr_q <= /else if (1'b0) ptr_q <= /@contention_4ch"
  "partial beat strobe full@csdma_channel.sv@s/chunk_strb = (chunk_n\[2:0\] == 3'd0) ? '1 :/chunk_strb = 1'b1 ? '1 :/@partial_last_beat"
  "ZERO_LEN after ADDR_ALIGN@csdma_channel.sv@s/end else if (rem_q == 32'd0) begin/end else if (rem_q == 32'd0 \&\& (src_q[2:0] | dst_q[2:0]) == 3'd0) begin/@errors"
  "W1C clears over a set@csdma_regs.sv@s/irq_status_q   <= (irq_status_q \& ~irq_clr) | irq_set;/irq_status_q   <= (irq_status_q | irq_set) \& ~irq_clr;/@w1c_and_masking"
)

for m in "${MUTANTS[@]}"; do
  IFS='@' read -r name file expr filter <<<"$m"
  dir=$WORK/src; rm -rf "$dir"; mkdir -p "$dir"
  cp -r "$REPO/rtl" "$dir/rtl"; cp -r "$REPO/include" "$dir/include"
  sed -i "$expr" "$dir/rtl/src/$file"
  if cmp -s "$REPO/rtl/src/$file" "$dir/rtl/src/$file"; then echo "ERROR  $name: sed did not apply"; continue; fi
  # Fresh tree per mutant; lint warnings are not fatal here (a mutant often leaves a signal
  # unused) so that the tests, not the linter, get to judge it.
  b=$WORK/build; rm -rf "$b"
  if ! { cmake -S "$dir/rtl" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
           -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCSDMA_VERILATOR_EXTRA=-Wno-fatal &&
         cmake --build "$b" -j "$JOBS"; } >"$WORK/build.log" 2>&1; then
    echo "ERROR  $name: build failed (see $WORK/build.log)"; continue
  fi
  if "$b/chipsim_rtl_test" --filter "$filter" >"$WORK/test.log" 2>&1; then
    echo "MISSED $name"
  else
    why=$(grep -m1 -E "Assertion failed|FAIL line|exception" "$WORK/test.log" | cut -c1-110)
    echo "CAUGHT $name: $why"
  fi
done
