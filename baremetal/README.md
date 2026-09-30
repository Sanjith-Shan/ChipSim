# baremetal/: freestanding AArch64 test of the DMA engine

Stage 2 of the bring-up ladder: the first software that touches the ChipSim DMA block on the
virtual platform, before any OS exists. It is what a firmware engineer would run to smoke-test a
new block: identify it, check reset values and access types, move data polled and by interrupt,
provoke every error it can without fault injection, abort, reset, run all channels at once and
check the performance counters against the spec's reference timing. Written against
`docs/REGISTERS.md` (spec 1.0) and the generated `include/chipsim_dma_regs.h`. No libc, no MMU.

## Files

| File | What it does |
|---|---|
| `start.S` | Entry at `0x41000000`. Detects the entry EL (1 or 2) and stays there; turns the MMU and D-cache off; installs the vector table; at EL2 sets `HCR_EL2.{IMO,FMO,AMO}` so interrupts are taken at EL2, and `ICC_SRE_EL2.{SRE,Enable}`; at EL1 sets `ICC_SRE_EL1.SRE`; sets up the stack, zeroes `.bss`, calls `main(entry_el)` |
| `vectors.S` | EL1 and EL2 vector tables. Each slot saves x0-x30, ELR, SPSR and calls `exc_dispatch()` |
| `exc.c/h` | Dispatch: IRQs go to the GIC driver; synchronous exceptions inside a *probe* are recorded and skipped; anything else prints ESR/EC/ELR/FAR/SPSR, fails the running test and powers off |
| `console.c/h` | PL011 at `0x09000000`, polled; `kprintf` with `%c %s %d %u %x %p`, `l`, `0`, width |
| `gic.c/h` | GICv3: finds this CPU's redistributor, wakes it, Group 1 setup of SGIs/PPIs/SPIs, affinity routing, system-register CPU interface (`ICC_PMR/BPR1/CTLR/IGRPEN1`), `IAR1`/`EOIR1` handler loop with a per-INTID handler table |
| `power.c/h` | PSCI `SYSTEM_OFF`: SMC, then HVC (EL1 only), then semihosting `SYS_EXIT`, each tried under a probe so the one that exists wins |
| `dma.c/h` | Driver layer: descriptor building and chain linking, start, poll, abort, soft reset, 64-bit PERF reads (HI/LO/HI), per-channel interrupt handler (read, W1C own bits, record), and the spec's reference timing (`dma_ref_desc_cycles`) |
| `lib.c/h` | `memset/memcpy/memcmp`, the CONTRACT.md xorshift32 fill pattern, compare helpers, a bump allocator over the DMA arena |
| `test.h`, `main.c` | Test table runner, `[ RUN ]` / `[ OK ]` / `[FAIL]` output, final verdict line, power off |
| `tests_platform.c` | Exception vectors (UDF, external abort), an SGI, and the generic-timer PPI: proves the IRQ path on any QEMU |
| `tests_dma.c` | The DMA tests (below) and the fault-recovery test |
| `linker.ld` | Link/load address `0x41000000`; 64 KiB stack; 8 MiB DMA arena from the next 1 MiB boundary, all inside the first 128 MiB of RAM |
| `Makefile` | Builds `baremetal.elf/.bin` (standard) and `baremetal-fault.elf/.bin` (`-DCHIPSIM_BM_FAULT_MODE`) out of tree |
| `run.sh` | Runs the ELF directly on QEMU with `-kernel` |

## Boot and entry flow

```
QEMU -kernel baremetal.elf (virtualization=on)   -> _start at EL2, PSCI by QEMU via SMC
QEMU -kernel baremetal.elf (no virtualization)   -> _start at EL1, PSCI by QEMU via HVC
TF-A BL1/BL2/BL31 -> U-Boot "go 0x41000000"      -> _start at EL2 (virtualization=on) or EL1,
                                                    PSCI by BL31 via SMC
_start: mask DAIF, MMU/D-cache off, VBAR, HCR_EL2/ICC_SRE, SP, zero .bss
main:   console, gic_init, DMA IRQ lines (INTID 44..47, level) enabled, unmask IRQ/SError
        platform tests -> DMA tests -> "CHIPSIM-BAREMETAL: PASS|FAIL" -> PSCI SYSTEM_OFF
```

The MMU stays off, so all data accesses are Device-nGnRnE: no cache maintenance is needed for
the DMA buffers, unaligned accesses would fault (hence `-mstrict-align`), and ordering against
the device is handled with a `DSB` before each `START` and after each completion. QEMU does not
model caches; nothing here makes claims about them.

## Tests

Each prints `[ RUN ] name`, then `[ OK ] name` or `[FAIL] name: reason`; `/chN` tests run once
per channel. Every DMA test starts from a `SOFT_RESET`, an empty arena and clear IRQ logs.

| Test | Checks (spec section) |
|---|---|
| `sync_exceptions` | UDF gives EC 0x00; a load from `0x80000000` gives a synchronous external abort (also proves it is a hole for the DMA error tests) |
| `gic_sgi` | SGI 1 to self is taken once through `ICC_IAR1_EL1` |
| `gic_timer_ppi` | EL1 physical timer PPI (INTID 30): pending at the GIC while PSTATE.I masks it, taken once, not pending after the source drops. Validates the line-watching method used below |
| `dma_probe` | `ID` reads `"CSMD"` and `VERSION` major 1; a bus error or mismatch gives a clear failure, and all DMA tests are then reported as skipped failures |
| `power_on_values` | every register at its reset value before anything wrote the block; lines low (2) |
| `id_version_caps` | ID, VERSION, CAPS and each CAPS field against the header (2.1) |
| `reset_values` | the same after `SOFT_RESET` (6) |
| `register_access` | RW masks of `IRQ_MASK`, `CH_CTRL`, `CH_DESC_HI`; W1C cannot set; RO registers ignore writes; unlisted offsets RAZ/WI; `START` without `ENABLE` ignored (2.2) |
| `polled_copy/chN` | 5003 bytes crossing a 4 KiB page on the source, `BURST`=N, polled; data, guard bytes, `BYTES_DONE`, `DESC_COUNT`, `CUR_DESC`; `DONE` recorded in `IRQ_STATUS` with the line low while masked (4.1, 4.2) |
| `irq_chain/chN` | 4-descriptor chain completed by interrupt, three ways: IRQ flags on two descriptors (DESC+DONE), no flags (DONE only), `DESC_IRQ_ALL` (DESC+DONE); only INTID 44+N fires, handler W1C drops the line (4.2) |
| `w1c_line/chN` | with IRQs masked at the CPU, watches the line at the GIC: masked status keeps it low, `IRQ_MASK` raises it, W1C of one bit keeps it high while another is pending, writes of other bits change nothing, last W1C drops it (2.1) |
| `error_outside_ram/chN` | head descriptor at `0x80000000`: `DESC_BUSERR`, ERR interrupt on the right INTID, `CUR_DESC` at the bad address, then a clean transfer (4.2) |
| `error_codes` | every ERR_CODE reachable without fault injection, round-robin over channels: `next`/`src`/`dst` outside RAM, `src` with bit 40 set, misaligned `next`, `len` 0, misaligned `src`/`dst`, `ZERO_LEN` winning over `ADDR_ALIGN`, a self-linked chain hitting `CHAIN_LEN` after 256; checks `CUR_DESC`, counts and the completed part, then recovers (2.2, 3, 4.2) |
| `abort/chN` | 64 x 4 KiB chain at `BURST`=0; while busy, `CH_DESC` writes and a second `START` are ignored; `ABORT` stops it at once with `ABORTED`, ERR interrupt, consistent counts, every completed chunk written and nothing after; `ABORT` when idle ignored; clean transfer after (2.2, 4.3) |
| `soft_reset` | all four channels busy with lines high, then `SOFT_RESET`: all registers at reset, lines low, nothing moves afterwards, all channels usable again (6) |
| `concurrent_4ch` | four 6-descriptor chains at once on disjoint memory, each completed by its own interrupt; data, counts, `PERF_BYTES` exact, `PERF_CYCLES` at least the no-contention sum (4.4, 7) |
| `perf_counters` | `PERF_BYTES` and `PERF_CYCLES` equal the reference timing exactly for single-channel transfers: `BURST` 4, 7 (acts as 4), 0, a 3-descriptor chain at `BURST` 1, and a `ZERO_LEN` failure (8 cycles); cleared by `SOFT_RESET` (5.1, 7) |
| `fault_recovery` | fault mode only: 64 chains of 8 x 512 bytes; on a bus error the chain is resumed from `CUR_DESC`; all data must end correct and every error must be a bus error (9) |

## Build and run

```
scripts/build_baremetal.sh                 # -> $CHIPSIM_WORK/out/baremetal/baremetal.{elf,bin}
baremetal/run.sh                           # QEMU -kernel at EL2, -icount shift=0, exits by itself
baremetal/run.sh --el1                     # entered at EL1 (no virtualization), PSCI via HVC
baremetal/run.sh --fault "-global chipsim-dma.fault-kind=src -global chipsim-dma.fault-rate=5"
scripts/run_boot.sh baremetal -icount shift=0   # TF-A -> U-Boot "go 0x41000000" (boot/)
```

`run.sh` uses `$CHIPSIM_QEMU`, default `$CHIPSIM_WORK/out/qemu/bin/qemu-system-aarch64` (QEMU
built with the DMA device). It runs `qemu-system-aarch64 -M virt,gic-version=3,virtualization=on
-cpu cortex-a57 -m 1G -nographic -no-reboot -icount shift=0 -kernel baremetal.elf` under
`timeout` and exits 0 only if the last line is `CHIPSIM-BAREMETAL: PASS (...)`.

- `-m 1G` matters: the error tests need `0x80000000` to be outside RAM.
- `-icount shift=0` matters for `abort` and `soft_reset`. The DMA model keeps time on QEMU's
  virtual clock, which without `-icount` is host time. On a loaded host the vCPU thread can be
  descheduled for several milliseconds between two register accesses, longer than the whole
  64-descriptor chain, so the test loses its race with the engine (`docs/bugs/baremetal.md`, BM3).
  With `-icount` virtual time advances only with executed instructions and the run is
  deterministic (the same abort point every run). The two tests retry a lost race a few times
  and then fail with "run QEMU with -icount".

## Real output

`baremetal/run.sh` on the ChipSim QEMU (`$CHIPSIM_WORK/out/qemu`), 2 s wall time; the same 32
tests pass with `--el1` and through TF-A + U-Boot (`scripts/run_boot.sh baremetal -icount shift=0`):

```
ChipSim bare-metal DMA test (DMA spec 1.0, virtual platform)
entry: EL2, MMU off, D-cache off; image 0x41000000-0x41009040
mode: standard (fault injection must be off)
[ RUN ] sync_exceptions
        UDF -> EC 0x00; load from 0x80000000 -> EC 0x25 DFSC 0x10 (external abort)
[ OK ] sync_exceptions
...
[ RUN ] dma_probe
        ChipSim DMA at 0x0b000000, ID 0x43534d44 ("CSMD"), INTIDs 44..47
[ OK ] dma_probe
...
[ RUN ] error_codes
        next outside RAM           ch0: ERR_CODE 1, CUR_DESC ok, 1 desc / 64 bytes counted; recovered
        src outside RAM            ch1: ERR_CODE 2, CUR_DESC ok, 1 desc / 64 bytes counted; recovered
        src bit 40 set             ch2: ERR_CODE 2, CUR_DESC ok, 0 desc / 0 bytes counted; recovered
        dst outside RAM            ch3: ERR_CODE 3, CUR_DESC ok, 0 desc / 0 bytes counted; recovered
        next not 32-aligned        ch0: ERR_CODE 4, CUR_DESC ok, 1 desc / 64 bytes counted; recovered
        len 0                      ch1: ERR_CODE 5, CUR_DESC ok, 1 desc / 64 bytes counted; recovered
        src not 8-aligned          ch2: ERR_CODE 8, CUR_DESC ok, 0 desc / 0 bytes counted; recovered
        dst not 8-aligned          ch3: ERR_CODE 8, CUR_DESC ok, 0 desc / 0 bytes counted; recovered
        len 0 and src misaligned   ch0: ERR_CODE 5, CUR_DESC ok, 0 desc / 0 bytes counted; recovered
        self-linked chain          ch1: ERR_CODE 6, CUR_DESC ok, 256 desc / 2048 bytes counted; recovered
[ OK ] error_codes
[ RUN ] abort/ch0
        aborted after 2 descriptors + 1320 bytes (9512 of 262144 bytes)
[ OK ] abort/ch0
...
[ RUN ] soft_reset
        4 of 4 channels busy at SOFT_RESET
[ OK ] soft_reset
[ RUN ] concurrent_4ch
        4 channels, 43452 bytes; PERF_CYCLES 12488, no-contention reference sum 12488
[ OK ] concurrent_4ch
[ RUN ] perf_counters
        1 desc, BURST=4               3000 bytes    858 cycles (reference 858)
        same, BURST=7 (acts as 4)     3000 bytes    858 cycles (reference 858)
        same, BURST=0                 3000 bytes   2258 cycles (reference 2258)
        3-desc chain, BURST=1         4204 bytes   2136 cycles (reference 2136)
        ZERO_LEN error                   0 bytes      8 cycles (reference 8)
[ OK ] perf_counters
CHIPSIM-BAREMETAL: PASS (32 tests)
```

Fault mode, `baremetal/run.sh --fault "-global chipsim-dma.fault-kind=src -global chipsim-dma.fault-rate=5"`
(likewise `desc` at 10 %: 54 faults, `dst` at 5 %: 116 faults, all recovered):

```
[ RUN ] fault_recovery
        FAULT-RECOVERY: 64 transfers ok; faults recovered: desc 0, src 116, dst 0
[ OK ] fault_recovery
CHIPSIM-BAREMETAL: PASS (5 tests)
```

On a QEMU without the DMA block (e.g. the distro 8.2), the platform tests pass and the run
ends with a clear failure:

```
[ RUN ] dma_probe
[FAIL] dma_probe: no DMA block at 0x0b000000: reading ID took a synchronous exception (ESR=0x96000010 EC=0x25 DFSC=0x10). Is this QEMU built with the chipsim-dma device?
[ RUN ] power_on_values
[FAIL] power_on_values: skipped: no ChipSim DMA block at 0x0b000000
...
CHIPSIM-BAREMETAL: FAIL (29/32)
```
