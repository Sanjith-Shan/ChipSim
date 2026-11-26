# driver/: Linux dmaengine driver for the ChipSim DMA engine

An out-of-tree kernel module, `chipsim-dma.ko`, that exposes the 4-channel ChipSim DMA block
(`docs/REGISTERS.md`, spec 1.0) as a standard `dmaengine` provider. It is ladder stage 4: proof
that the virtual platform runs unmodified kernel infrastructure. The kernel's own `dmatest`
module drives it, and the test runs on the full boot chain (TF-A, U-Boot, Linux) on our QEMU
build with the `chipsim-dma` device model.

| File | What |
|---|---|
| `chipsim-dma.c` | the driver (one file, about 690 lines) |
| `Kbuild` | out-of-tree build; adds the include paths described below |
| `test/chipsim-dmatest` | guest helper, installed as `/root/chipsim-dmatest` in the initramfs |
| `test/chipsim-dma-abort-test.c` | test module: terminates a running copy on each channel |
| `test/dmatest_console.py` | host side: boots, drives the serial console with pexpect, checks |
| `../scripts/build_driver.sh` | builds the module against the kernel build tree |
| `../scripts/run_dmatest.sh` | builds, repacks the initramfs, boots, runs dmatest, writes JSON |

Kernel: the pinned `LINUX_TAG` in `scripts/versions.env` (v6.18.66). The code uses that
version's APIs (`virt-dma` with its tasklet, `void .remove`, `dmaenginem_async_device_register`).

## Design

### Probe

`platform_driver` matching `"chipsim,dma-1.0"` (the node QEMU `virt` generates).

1. `devm_platform_ioremap_resource`, then check `ID` == `"CSMD"`, `VERSION` major 1, and `CAPS`
   (4 channels, 8-byte bus, power-of-two burst, sane address width). A mismatch fails the probe.
2. DMA mask from `CAPS.ADDR_BITS` (40 bits).
3. `SOFT_RESET`: every channel idle, `IRQ_STATUS`/`IRQ_MASK`/`PERF_*` cleared, all lines low,
   before any interrupt is requested.
4. Four `virt-dma` channels and four interrupts (`<dev>:ch<n>` in `/proc/interrupts`).
5. Unmask `DONE` and `ERR` for all channels (`DESC` is never used).
6. `dmaenginem_async_device_register`, then `of_dma_controller_register` with
   `of_dma_xlate_by_chan_id`, so a DT client can say `dmas = <&dma 2>`.

Teardown is all devm, in reverse: debugfs, OF DMA, dmaengine unregister, then a soft reset and
`tasklet_kill` per channel, and only then the IRQs are freed.

### dmaengine flow

`DMA_MEMCPY` only. `copy_align = DMAENGINE_ALIGN_8_BYTES` because the hardware rejects a
`src`/`dst` that is not 8-byte aligned (`ADDR_ALIGN`); `dmatest` and other well-behaved clients
honour it, and `device_prep_dma_memcpy` returns NULL for a misaligned request rather than
letting the hardware fail it.

```
prep_dma_memcpy   kzalloc a csdma_desc + one 32-byte hw descriptor from the channel's dma_pool
                  (coherent, 32-byte aligned): src, dst, len, flags = LAST.  vchan_tx_prep().
tx_submit         virt-dma (cookie assigned, onto desc_submitted)
issue_pending     vchan_issue_pending(); if the channel is idle, start the first issued one:
                  CH_DESC_LO/HI = hw descriptor, CH_CTRL = ENABLE | BURST | START
IRQ (DONE)        vchan_cookie_complete() (callback runs in the virt-dma tasklet), start next
IRQ (ERR)         complete with dmaengine_result {READ_FAILED | WRITE_FAILED | ABORTED,
                  residue}, count it, start next. No reset needed: the channel is idle with
                  CH_STATUS.ERROR set, and the next START clears it.
tx_status         dma_cookie_status(); residue = len - CH_BYTES_DONE for the active transfer,
                  len for a queued one (DMA_RESIDUE_GRANULARITY_BURST: BYTES_DONE grows per chunk)
terminate_all     ABORT the active transfer, wait for BUSY = 0, clear the channel's IRQ_STATUS
                  bits, free everything queued
synchronize       synchronize_irq() + vchan_synchronize()
alloc/free_chan   create / destroy the channel's dma_pool (free also terminates + synchronizes,
                  so dma_pool_destroy() would complain about any leaked descriptor)
```

One hardware descriptor per transaction, and one transaction in flight per channel. The
hardware could walk a chain of queued transactions, but per-descriptor completion would then
need `DESC` interrupts plus `CH_DESC_COUNT` bookkeeping; not worth it for this stage.

### Interrupts and the W1C acknowledge

`IRQ_STATUS` is one W1C register shared by all four channels, and each channel has its own
level-high line: line `n` is high while any of `DONE[n]`, `DESC[n]`, `ERR[n]` is pending and
unmasked. The handler for channel `n`, under the channel's `vc.lock`:

1. reads `IRQ_STATUS` and keeps only channel `n`'s bits (`CSDMA_IRQ_CH_ALL(n)`);
2. writes back exactly those bits;
3. completes the active descriptor (`ERR` wins over `DONE`) and starts the next.

Why exactly those bits:

- **Only this channel's bits.** Writing back the whole value read would clear another
  channel's pending `DONE` whose handler has not run yet (it may be running on the other CPU).
  That channel would then find nothing pending and its transfer would never complete.
- **Only the bits seen.** Writing `CSDMA_IRQ_CH_ALL(n)` blindly could clear an event raised
  after the read. With exactly the bits seen, and the spec's set-wins rule (4.4: a W1C does not
  clear a bit the hardware sets at that same instant), a new event either happens after the
  write (stays pending, line stays high, the handler runs again) or at the same instant (set
  wins, same result). No event is lost to the acknowledge.
- **Acknowledge before starting the next transfer.** `START` does not clear `IRQ_STATUS`; any
  `DONE`/`ERR` pending for channel `n` after the acknowledge belongs to the new transfer.

`terminate_all` races the hardware: the chain can finish at the instant `ABORT` is written (the
abort is then ignored, spec 4.4) or the abort raises `ERR(ABORTED)`. Either way, once `BUSY` is
0 nothing can raise a new event for that channel, so `terminate_all` clears all of the
channel's `IRQ_STATUS` bits. That is done under `vc.lock`, and the handler reads `IRQ_STATUS`
under the same lock, so a handler already spinning on the lock sees nothing pending afterwards
(`IRQ_NONE`) instead of completing the next transfer with the old event.

### debugfs

`/sys/kernel/debug/chipsim-dma/<device>/`:

- `stats`: per channel `transfers bytes errors aborts last_err` (driver counters, under
  `vc.lock`), plus the hardware `PERF_CYCLES` and `PERF_BYTES` (64-bit, read HI/LO/HI).
- `regs`: global registers; `ch<n>/regs`: the channel's registers (`debugfs_regset32`).

## Build

On the Linux build host (`tools/wsl '<cmd>'` from a Mac):

```
scripts/build_linux.sh normal          # kernel build tree, owned by boot/
scripts/build_driver.sh normal         # -> $CHIPSIM_WORK/out/driver/chipsim-dma.ko
scripts/build_driver.sh debug          # -> chipsim-dma.debug.ko against build/linux-debug
```

`build_driver.sh` copies the source to `$CHIPSIM_WORK/build/driver-<variant>/` and runs
`make -C $CHIPSIM_WORK/build/linux M=... modules W=1`. **virt-dma**: `drivers/dma/virt-dma.h`
(and the `dmaengine.h` next to it, which it includes) are private to `drivers/dma/` and not
installed as public headers. `Kbuild` adds `-I$(CHIPSIM_KSRC)/drivers/dma`, the kernel
*source* tree the build tree was configured from; the `vchan_*` functions themselves are
built in (`CONFIG_DMA_VIRTUAL_CHANNELS=y` in `boot/linux/chipsim.config`). This is the usual
way out-of-tree dmaengine drivers use virt-dma; the header must match the kernel exactly,
which it does because it comes from the same tree. The register definitions come from the
generated `include/chipsim_dma_regs.h` (`-I$(CHIPSIM_INCLUDE)`). The script also runs
`checkpatch.pl --strict` and logs the result.

## Run

```
scripts/run_dmatest.sh normal [--iterations N] [--out DIR]
scripts/run_dmatest.sh debug              # Image.debug: KASAN + DMA_API_DEBUG + lockdep
scripts/run_dmatest.sh normal --fault desc:5            # error path, see below
scripts/run_dmatest.sh normal --qemu-args "-trace chipsim_dma_irq -D /tmp/q.log"
scripts/run_dmatest.sh normal --out DIR -- -qmp unix:/tmp/q.sock,server=on,wait=off \
    -trace 'chipsim_dma_*' -D /tmp/trace.log
```

Everything after a literal `--` goes verbatim to `scripts/run_boot.sh`, and from there to QEMU:
QMP, traces, `-global` device properties. `--qemu-args` (one string, split on spaces) and
`--fault` still work and combine with it. QEMU trace output goes to stderr, which is the
console pty, unless `-D FILE` is given; use `-D` so traces do not mix with the serial console
being parsed. Fault mode (fault checks, abort test and multi-thread pass skipped) is selected
by `--fault` or by `-global chipsim-dma.fault-kind=K` together with a non-zero
`-global chipsim-dma.fault-rate=N` after `--`. The arguments used are recorded in
`summary.json` (`qemu_args`).

It builds the module, repacks the initramfs with `scripts/repack_rootfs.sh` (module under
`lib/modules/<kver>/extra/`, helper under `/root`), and boots with
`scripts/run_boot.sh linux --initrd ...`. `test/dmatest_console.py` then:

1. waits for `CHIPSIM-BOOT-OK`, `insmod`s the module, checks the probe message, finds the
   bound device and checks its four lines in `/proc/interrupts`;
2. `modprobe dmatest` and runs four passes through `/sys/module/dmatest/parameters`
   (`alignment=-1`, so dmatest takes the 8-byte rule from `copy_align`):

   | Pass | Channels | What it exercises |
   |---|---|---|
   | concurrent | 0-3, 1 thread each | all channels busy at once, random lengths/offsets |
   | queued | 0, 4 threads | transactions queued behind the active one (IRQ starts next) |
   | polled | 1, `polled=Y` | `tx_status` polling via `dma_sync_wait`, `terminate_sync` per test |
   | large | 2-3, `norandom=Y`, 256 KiB | long transfers, chunks split at 4 KiB pages |

3. reads `stats` and `/proc/interrupts` again, `rmmod dmatest`;
4. (not in `--fault` mode) loads `chipsim-dma-abort-test.ko`, see below;
5. `rmmod chipsim_dma` (exercises
   `free_chan_resources` and the remove path), saves the full kernel log (the guest drains
   `dmesg -c` into `/root/dmesg.log` as it goes, and boots with `log_buf_len=8M`, so nothing
   wraps away), and powers off.

It fails (exit 1) on any dmatest failure, a missing summary line, debugfs `transfers` not
equal to the dmatest test count, `PERF_BYTES` not equal to the driver's byte count, a channel
that took no interrupt, or any `BUG:`, `KASAN`, `DMA-API`, `WARNING:` (and a few lockdep/oops
strings) in `dmesg`. Output: `console.log`, `dmesg.txt`, `summary.json`.

## Limits

- `DMA_MEMCPY` only. No slave/peripheral transfers, scatter-gather, cyclic, memset, interleaved.
- `src` and `dst` must be 8-byte aligned (hardware rule); a transaction is at most 4 GiB - 1.
- One hardware descriptor per transaction, one transaction in flight per channel; queued
  transactions are not chained in hardware.
- No `device_pause`/`device_resume` (the hardware has no pause), no runtime or system PM.
- Errors are reported per transaction through `dmaengine_result` (`callback_result`).
  `tx_status` of a finished cookie says `DMA_COMPLETE` whatever its result (virt-dma cookies).
- The abort test cannot force the IRQ for an abort's `ERR` to arrive late on another CPU, after
  the next `START`. That is the case the `IRQ_STATUS` clear in `terminate_all` exists for.
  Removing that clear still passes, because the IRQ is normally taken as soon as `vc.lock` is
  released and the handler's no-active-descriptor path consumes it.
- A virtual platform: QEMU does not model caches, so nothing here demonstrates cache
  coherency handling beyond using the standard DMA API correctly.

### Abort test: terminate_all on a running transfer

dmatest never terminates a transfer the hardware is still copying, so
`test/chipsim-dma-abort-test.c` does it through the public dmaengine API, once per channel:

1. Submit an 8 MiB memcpy: 65536 chunks of 36 cycles, 23.6 ms of guest time (spec 5.1).
   The buffers come from `dma_alloc_coherent` (CMA, because one descriptor needs physically
   contiguous memory beyond the 4 MiB page-allocator limit).
2. Poll `tx_status` until the residue drops below `len`, then `dmaengine_terminate_sync()`.
3. Check the completion callback did not report success and `tx_status` is not
   `DMA_COMPLETE`.
4. Check the destination. dst is prefilled with `~src` and both buffers are page aligned, so
   the first differing byte gives the abort boundary D (a multiple of 128).
   - `dst[0, D)` must equal src. The in-flight chunk `[D, D+128)` is undefined (spec 4.3) and
     not checked. `[D+128, len)` must be untouched.
   - D must be at or beyond the progress seen before the abort (`len - residue`).
5. Run a fresh 1 MiB copy, which must complete with correct data.

Without `-icount`, the guest clock runs on while QEMU's vCPU thread is descheduled, so on a
loaded host the whole copy can finish before the test looks at it (the ladder-reliability
experiment saw this once in 20 runs at 4 MiB). An attempt is **inconclusive** when the copy was
complete at the first poll, or the destination shows it finished before the `ABORT` landed
(spec 4.4 then ignores the abort). An inconclusive attempt is neither pass nor fail; it is
retried with a longer copy: 8 MiB, then 12 MiB, at most 4 attempts.

12 MiB is the cap because the ChipSim kernels reserve 32 MiB of CMA, and two 16 MiB buffers
would take all of it. If 12 MiB cannot be allocated, the test uses the largest multiple of
4 MiB that fits. Each result line reports `attempts=N inconclusive=M`, and so does
`summary.json` (`abort_test.attempts`, `abort_test.inconclusive`). Still inconclusive after
the last attempt is a FAIL whose message starts with "inconclusive"; any real check failing
is a FAIL at once.

`dmatest_console.py` then checks the driver's counters per channel and `IRQ_STATUS == 0`:
- `aborts` +1 and `errors` +0;
- `transfers` +1 for the fresh copy, plus up to one per inconclusive attempt, since a copy that
  finished may or may not have been counted, depending on whether its DONE interrupt beat
  `terminate_all`. As a check of the test itself, a
driver with the `ABORT` write removed from `terminate_all` fails every channel. Data was
written past the in-flight chunk, or the copy ran to completion, and `aborts` stayed 0.

### Fault injection: the error path

`scripts/run_dmatest.sh normal --fault KIND:RATE` boots QEMU with the device's fault injection
(`-global chipsim-dma.fault-kind=desc|src|dst -global chipsim-dma.fault-rate=<percent>`,
REGISTERS.md section 9). Failures are then expected. The run passes only if every dmatest
failure matches exactly one driver-counted error (`failures == errors`,
`transfers + errors == tests`), and transfers keep succeeding after errors (the channel
recovers). Only the one-thread-per-channel passes run in this mode: a dmatest thread that ends
with failures calls `dmaengine_terminate_sync()` on its channel, which would also kill the
other threads' transfers (`docs/bugs/driver.md` D3).

## Sample output

All from `scripts/run_dmatest.sh` on the build host (Ubuntu 24.04), kernel 6.18.66-chipsim,
our QEMU 11.1.4 with the `chipsim-dma` model, 2 x Cortex-A57, run on 2026-12-04.

`scripts/run_dmatest.sh normal --out results/dmatest/normal` (500 iterations):

```
chipsim-dma b000000.dma: ChipSim DMA 1.0: 4 channels, 40-bit addresses, 16-beat bursts, irqs 21-24

dmatest: kernel 6.18.66-chipsim on QEMU emulator version 11.1.4 (v11.1.4-dirty)
  [concurrent] dma0chan0-copy0: summary 500 tests, 0 failures 1404.89 iops 11306 KB/s (0)
  [concurrent] dma0chan3-copy0: summary 500 tests, 0 failures 1044.13 iops 8453 KB/s (0)
  [concurrent] dma0chan2-copy0: summary 500 tests, 0 failures 1085.66 iops 8761 KB/s (0)
  [concurrent] dma0chan1-copy0: summary 500 tests, 0 failures 926.24 iops 7532 KB/s (0)
  [queued] dma0chan0-copy1: summary 250 tests, 0 failures 878.33 iops 7314 KB/s (0)
  [queued] dma0chan0-copy2: summary 250 tests, 0 failures 833.58 iops 6655 KB/s (0)
  [queued] dma0chan0-copy3: summary 250 tests, 0 failures 846.27 iops 7071 KB/s (0)
  [queued] dma0chan0-copy0: summary 250 tests, 0 failures 812.27 iops 6468 KB/s (0)
  [polled] dma0chan1-copy0: summary 125 tests, 0 failures 2126.57 iops 18271 KB/s (0)
  [large] dma0chan2-copy0: summary 20 tests, 0 failures 416.64 iops 106660 KB/s (0)
  [large] dma0chan3-copy0: summary 20 tests, 0 failures 247.80 iops 63437 KB/s (0)
dmatest: 3165 tests, 0 failures, 36504896 bytes, 9.7 s -> PASS
```

The iops and KB/s are host-dependent QEMU numbers (the model runs on the virtual clock, and
dmatest's own buffer fill and verify dominate). They say nothing about hardware.

`/sys/kernel/debug/chipsim-dma/b000000.dma/stats` after the passes, and `/proc/interrupts`.
Interrupts equal completed transfers on every channel: no spurious or missing interrupts.
`PERF_BYTES` (hardware) equals the driver's byte count. GIC hwirq 44-47 are SPI 12-15.

```
ch0 transfers=1500 bytes=12476664 errors=0 aborts=0 last_err=0
ch1 transfers=625 bytes=5264696 errors=0 aborts=0 last_err=0
ch2 transfers=520 bytes=9374936 errors=0 aborts=0 last_err=0
ch3 transfers=520 bytes=9388600 errors=0 aborts=0 last_err=0
perf_cycles=10319784
perf_bytes=36504896

 21:       1500          0    GICv3  44 Level     b000000.dma:ch0
 22:        625          0    GICv3  45 Level     b000000.dma:ch1
 23:        520          0    GICv3  46 Level     b000000.dma:ch2
 24:        520          0    GICv3  47 Level     b000000.dma:ch3
```

Abort test, `scripts/run_dmatest.sh debug` (8 MiB copies, after the retry change; dmatest in
the same run: 1266 tests, 0 failures). Counters after it: `aborts=1` on every channel,
`IRQ_STATUS = 0x00000000`.

```
  [abort] dma0chan0: PASS aborted at 219264 of 8388608 bytes (residue 8269568 before terminate) attempts=1 inconclusive=0, fresh 1048576-byte copy ok
  [abort] dma0chan1: PASS aborted at 138496 of 8388608 bytes (residue 8367872 before terminate) attempts=1 inconclusive=0, fresh 1048576-byte copy ok
  [abort] dma0chan2: PASS aborted at 145536 of 8388608 bytes (residue 8376448 before terminate) attempts=1 inconclusive=0, fresh 1048576-byte copy ok
  [abort] dma0chan3: PASS aborted at 658816 of 8388608 bytes (residue 8170880 before terminate) attempts=1 inconclusive=0, fresh 1048576-byte copy ok
```

Under host load (3 cores spinning at `nice 19`, load average about 7-11), 10 consecutive
`scripts/run_dmatest.sh normal --iterations 50` runs: 10 PASS, 40 of 40 channel tests
conclusive at the first attempt, 0 retries, 0 inconclusive.

Fault injection, `scripts/run_dmatest.sh normal --iterations 200 --fault <kind>:<rate>`:

| Fault | Tests | dmatest failures | Driver errors (ERR_CODE) | Result |
|---|---|---|---|---|
| `desc:5` | 866 | 50 | 50 (1, DESC_BUSERR) | PASS |
| `src:1` | 866 | 393 | 393 (2, SRC_BUSERR) | PASS |
| `dst:1` | 866 | 397 | 397 (3, DST_BUSERR) | PASS |

```
chipsim-dma b000000.dma: ch3: transfer failed: source bus error (ERR_CODE 2), 11888 of 16272 bytes copied
chipsim-dma b000000.dma: ch2: transfer failed: destination bus error (ERR_CODE 3), 8120 of 10872 bytes copied
```

No `BUG:`/`KASAN`/`DMA-API`/`WARNING:` line in any of these runs' dmesg.

Debug kernel (`Image.debug`, 6.18.66-chipsim-debug: KASAN generic, `DMA_API_DEBUG`, lockdep,
`DEBUG_ATOMIC_SLEEP`), `scripts/run_dmatest.sh debug` (200 iterations):

```
dmatest: kernel 6.18.66-chipsim-debug on QEMU emulator version 11.1.4 (v11.1.4-dirty)
dmatest: 1266 tests, 0 failures, 14228616 bytes, 42.7 s -> PASS
```

and `scripts/run_dmatest.sh debug --fault desc:5 --iterations 100`: 433 tests, 21 failures,
21 driver errors, PASS. Neither run reported anything from KASAN, DMA-API debug or lockdep,
including across `rmmod` (channel release, `dma_pool_destroy`, device removal).
