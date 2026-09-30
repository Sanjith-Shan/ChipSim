# Bare-metal test: bugs found and spec readings

Real problems hit while building and running `baremetal/` (stage 2 of the bring-up ladder).
Symptom, how it was caught, root cause, fix. Model-versus-spec findings are listed with the
register values seen and the spec section they contradict.

## Spec readings (ambiguities resolved by the natural reading)

- **"Outside RAM" on the virt platform.** Section 8 defines "everything outside RAM is a bus
  error" for the vector platform. On QEMU `virt` the DMA master sees the whole system address
  space, so the error tests use the spec's fault window `0x8000_0000`, which is a hole only
  when RAM is at most 1 GiB (`-m 1G`). The `sync_exceptions` test checks that the CPU takes an
  external abort there, so a larger RAM size shows up as a clear failure instead of a confusing
  DMA result.
- **`CH_CUR_DESC` after an abort.** 4.2 step 8 sets `cur = next` and step 2.1 sets `CH_CUR_DESC`
  at the next fetch with no gap (5.1), so after an `ABORT` the test expects `CH_CUR_DESC` to be
  the descriptor at index `CH_DESC_COUNT` of the chain.
- **`PERF_CYCLES` for a failed transfer.** Section 7 adds "the whole number of cycles since its
  `START`" when a channel leaves `BUSY` for any reason; with 5.1's detection points a `ZERO_LEN`
  failure therefore adds `LAT_RD + FETCH_BEATS + T_DEC` = 8 cycles and no bytes.

## Findings in other layers

### BM1. ChipSim QEMU aborts at machine creation (duplicate property `chipsim-dma`)

- **Symptom:** the first `baremetal/run.sh` on `$CHIPSIM_WORK/out/qemu/bin/qemu-system-aarch64`
  (built 2026-12-04 10:49) never reached the guest:
  `Unexpected error in object_property_try_add() at ../../src/qemu/qom/object.c:1360:
  qemu-system-aarch64: attempt to add duplicate property 'chipsim-dma' to object (type
  'virt-11.1-machine')`, then QEMU aborted (core dump).
- **Caught by:** bare metal (stage 2), first run on the ChipSim QEMU.
- **Root cause:** `qemu/patches/0002-hw-arm-virt-wire-in-chipsim-dma-...patch` registers a
  machine class property `chipsim-dma` (the on/off switch, `object_class_property_add_bool`) and
  then adds the device as a QOM child with the same name
  (`object_property_add_child(OBJECT(vms), "chipsim-dma", ...)`). Child links are properties too,
  so the second add collides.
- **Fix:** by the QEMU device owner: the child is now `chipsim-dma0`. The installed binary had
  been built before that patch change; an incremental `scripts/build_qemu.sh` produced a working
  one (11:15). Nothing worked around in the bare-metal test.

## Bugs in the bare-metal test itself

### BM2. `error_codes` CHAIN_LEN case compared 64 bytes that were never written

- **Symptom:** first run on the ChipSim QEMU: `[FAIL] error_codes: completed part: byte 8 of 64
  differs: 0xee, expected 0xeb`, right after the nine other error cases passed.
- **Caught by:** bare metal, first run on the ChipSim QEMU.
- **Root cause:** test bug. The self-linked descriptor has `len` 8, so 256 completions write the
  same 8 bytes; the check used `MIN(BYTES_DONE, 64)` = 64 bytes of expected data. The model was
  right (`ERR_CODE` 6, `DESC_COUNT` 256, `BYTES_DONE` 2048).
- **Fix:** compare `MIN(d0.len, 64)` bytes.

### BM3. `abort` and `soft_reset` lost their race with the engine on a loaded host

- **Symptom:** `abort/ch0: chain finished before it could be aborted (CH_STATUS=0x00000002,
  8114 us after START, reference 1971 us)`; on other channels `START while BUSY restarted the
  chain (DESC_COUNT 37 -> 16)` and `soft_reset: before reset: ch0 CH_STATUS=0x00000002`.
- **Caught by:** bare metal, first runs on the ChipSim QEMU (build host load average ~10).
- **Root cause:** the model times transfers on `QEMU_CLOCK_VIRTUAL`, which without `-icount` is
  host time. Measured with `CNTVCT`: 6-8 ms of virtual time passed between the `START` write and
  the very next register read, because the vCPU thread was descheduled. The 64 x 4 KiB chain
  needs 1.97 ms of model time, so it completed; the "restarted" reports were a later `START`
  correctly honoured on an idle channel. Not a model bug.
- **Fix:** `run.sh` runs QEMU with `-icount shift=0` (virtual time follows instructions, so the
  run is deterministic: abort lands at 2 descriptors + 1320 bytes every time). The two tests
  recognise a lost race (chain already `DONE`), retry up to four times, and otherwise fail
  with "run QEMU with -icount". `scripts/run_boot.sh baremetal` needs `-icount shift=0` too.
