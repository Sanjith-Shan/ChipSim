# Boot chain: TF-A -> U-Boot -> Linux on the ChipSim virtual platform

QEMU `virt` (`secure=on,virtualization=on,gic-version=3`, Cortex-A57 x2, 1 GiB) runs

```
BL1 (EL3, flash) -> BL2 (S-EL1) -> BL31 (EL3, stays resident) -> U-Boot (BL33, NS-EL2)
   -> Linux (entered at EL2, runs at EL1, keeps a hyp stub at EL2) -> BusyBox shell (EL0)
   or -> bare-metal test via `go 0x41000000` (EL2, MMU/caches off)
```

Everything below comes from real runs on the build host (Ubuntu 24.04, WSL2, 4 cores shared
with other builds). The complete log of the run that is annotated is at the end of this file and
in `results/boot/boot-linux-3.log`. It is a virtual platform: nothing here ran on hardware.

Versions (`scripts/versions.env`): TF-A v2.16.0, U-Boot v2026.10, Linux v6.18.66 (LTS),
Buildroot 2026.02.3 (LTS). QEMU: ChipSim build at `$CHIPSIM_WORK/out/qemu/bin/qemu-system-aarch64`.

## Regenerate

```
# build (each script is idempotent; logs in $CHIPSIM_WORK/build/logs/)
scripts/build_linux.sh normal && scripts/build_rootfs.sh && scripts/build_tfa.sh

# three timestamped boots to the shell, then poweroff (results/boot/boot-linux-{1,2,3}.log)
mkdir -p results/boot
for i in 1 2 3; do
  boot/tools/stamp_log.py --timeout 180 --out results/boot/boot-linux-$i.log \
    --expect "chipsim# " \
    --send 'uname -a; cat /proc/cmdline; dmesg | grep -e "started at" -e "psci:" -e "Machine model"; poweroff' \
    --expect "reboot: Power down" -- scripts/run_boot.sh linux
done
boot/tools/boot_timeline.py results/boot/boot-linux-*.log      # the timeline table below

# bare-metal path check (prints the EL it was entered at)
boot/tools/stamp_log.py --timeout 60 --out results/boot/boot-baremetal-el_probe.log -- \
  scripts/run_boot.sh baremetal --bin $CHIPSIM_WORK/out/el_probe.bin
```

(On the Mac: wrap each command in `tools/wsl '...'`, then `tools/wsl --pull results/boot`.)

## Timeline

Clock: **host monotonic time**, in ms since `stamp_log.py` started `run_boot.sh`, taken when the
first byte of each console line came out of QEMU's serial pipe. It is not guest time. A stage
starts at its first console line (marker regexes in `boot/tools/boot_timeline.py`) and ends where
the next one starts. Runs were made while a debug-kernel build (`-j3`) and other agents' jobs
loaded the host (load average about 5 on 4 cores), so treat the numbers as "loaded host" figures.

| Stage | EL | starts at (ms, median) | duration (ms, median) | durations per run (ms) |
|---|---|---|---|---|
| QEMU start -> first BL1 output | - | 0 | 132 | 207, 119, 132 |
| TF-A BL1 (boot ROM) | EL3 | 132 | 5 | 5, 8, 2 |
| TF-A BL2 (trusted boot firmware) | S-EL1 | 134 | 28 | 22, 28, 31 |
| TF-A BL31 (EL3 runtime) init | EL3 | 165 | 19 | 24, 18, 19 |
| U-Boot proper (BL33) to bootcmd | EL2 | 184 | 292 | 436, 282, 292 |
| U-Boot script + booti (load, FDT fixup) | EL2 | 476 | 95 | 96, 95, 84 |
| Linux kernel init | EL2 entry, runs EL1 | 560 | 1313 | 1313, 1269, 1352 |
| Userspace: BusyBox init + rcS | EL0 | 1912 | 1520 | 1676, 1372, 1520 |
| Shell prompt reached | EL0 | 3432 | - | - |

Total, QEMU start to shell: 3432 ms (median of 3 runs: 3778, 3193, 3432).

Notes on reading it:
- BL1's lines all arrive in one pipe read (`132.392` for all eleven in run 3), so the BL1 figure
  is below the tool's resolution: it says "a few ms", not more.
- The guest's own clock is in the kernel's printk stamps (generic timer, 62.5 MHz): in run 3 the
  kernel reached `Run /init` at guest `1.177031` s, while host time spent in the kernel stage was
  1352 ms. For deterministic guest time add `-icount shift=0` (any extra args go to QEMU);
  `run_boot.sh baremetal` does this by default.
- The biggest U-Boot cost is between `Flash: 32 MiB` (249.6 ms) and the environment line
  (448.1 ms): U-Boot probing the CFI flash. Userspace time is mostly Buildroot's stock rc
  scripts (`S20seedrng`, `S40network`, `S50crond`).

## Walkthrough of the log (run 3)

Line prefixes are the host ms stamps from `stamp_log.py`.

### QEMU and the loaders

```
[    33.102] run_boot: .../qemu-system-aarch64 -machine virt,secure=on,virtualization=on,gic-version=3 -cpu cortex-a57 -smp 2 -m 1024 -nographic -no-reboot -bios .../out/flash.bin -device loader,file=.../out/Image,addr=0x42000000,force-raw=on -device loader,file=.../rootfs.cpio.gz.uimg,addr=0x48000000,force-raw=on -device loader,file=.../out/boot-linux.scr,addr=0x40c00000,force-raw=on
```

`-bios flash.bin` puts BL1 (offset 0) and the FIP (offset 256 KiB) in secure flash at address 0,
where the cores start in EL3. The three `-device loader` items copy the kernel, the initramfs
(wrapped as a U-Boot ramdisk image so booti knows its size) and the U-Boot script into RAM
before the first instruction runs. With `secure=on` and a `-bios` image, QEMU also writes its
generated device tree to the start of RAM, `0x40000000`. Memory map: `boot/README.md`.

### BL1: EL3, boot ROM

```
[   132.392] NOTICE:  Booting Trusted Firmware
[   132.392] NOTICE:  BL1: v2.16.0(release):v2.16.0
[   132.392] INFO:    BL1: RAM 0xe0ee000 - 0xe0f6000
[   132.392] INFO:    BL1: Loading BL2
[   132.392] INFO:    Loading image id=1 at address 0xe05b000
[   132.392] INFO:    Image id=1 loaded: 0xe05b000 - 0xe062200
[   132.392] NOTICE:  BL1: Booting BL2
[   132.392] INFO:    Entry point address = 0xe05b000
[   132.392] INFO:    SPSR = 0x3c5
```

BL1 runs from flash at EL3 (reset EL). It picks the primary core (the secondaries wait in a
poll loop until released through PSCI), sets up its RAM in secure SRAM (`0x0e0ee000`), reads
BL2 (image id 1) out of the FIP into secure SRAM at `0x0e05b000`, and enters it.
**How the EL shows:** `SPSR = 0x3c5` is the state BL2 is entered in: M[3:0] = `0b0101` = EL1h,
DAIF masked. Because BL1 enters it from EL3 with secure state kept, BL2 runs at **S-EL1**.

### BL2: S-EL1, loads the rest

```
[   134.002] NOTICE:  BL2: v2.16.0(release):v2.16.0
[   136.097] INFO:    BL2: Doing platform setup
[   143.108] INFO:    BL2: Loading image id 3
[   145.059] INFO:    Loading image id=3 at address 0xe090000
[   146.928] INFO:    Image id=3 loaded: 0xe090000 - 0xe09c067
[   148.173] INFO:    BL2: Loading image id 5
[   148.901] INFO:    Loading image id=5 at address 0x60000000
[   158.269] INFO:    Image id=5 loaded: 0x60000000 - 0x60170cb8
[   160.352] NOTICE:  BL1: Booting BL31
[   161.184] INFO:    Entry point address = 0xe090000
[   162.317] INFO:    SPSR = 0x3cd
```

BL2's platform setup edits the device tree QEMU left at `0x40000000`: it adds the `/psci` node
(QEMU's own tree has `enable-method = "psci"` on the CPUs but no `/psci` node when it runs
firmware in EL3; checked with `-machine dumpdtb`). It then loads BL31 (image id 3) into secure
SRAM at `0x0e090000` and BL33 = U-Boot (image id 5) into normal DRAM at `0x60000000`. BL2 cannot
enter EL3 itself: it hands control back to BL1 with an SMC, and BL1 jumps to BL31, which is why
the line says `BL1: Booting BL31`. `SPSR = 0x3cd`: M = `0b1101` = **EL3h**.

### BL31: EL3, the resident runtime

```
[   165.160] NOTICE:  BL31: v2.16.0(release):v2.16.0
[   168.343] INFO:    GICv3 without legacy support detected.
[   168.343] INFO:    ARM GICv3 driver initialized in EL3
[   168.343] INFO:    Maximum SPI INTID supported: 287
[   168.343] INFO:    BL31: Initializing runtime services
[   168.343] INFO:    BL31: Preparing for EL3 exit to normal world
[   168.794] INFO:    Entry point address = 0x60000000
[   169.705] INFO:    SPSR = 0x3c9
```

BL31 sets up the GICv3 for the secure side (built with `QEMU_USE_GIC_DRIVER=QEMU_GICV3`),
installs its runtime services and exits to the normal world at U-Boot's entry `0x60000000`.
`SPSR = 0x3c9`: M = `0b1001` = **EL2h, non-secure**. BL31 is the only BL that stays: it remains
in secure SRAM at EL3 and answers SMCs for the rest of the run. That is **PSCI** (CPU_ON for the
secondary core, CPU_OFF/SUSPEND, SYSTEM_OFF, SYSTEM_RESET) plus the SMCCC queries (version,
arch workarounds). Linux finds it through the device tree later:

```
[   639.669] [    0.000000] psci: probing for conduit method from DT.
[   639.669] [    0.000000] psci: PSCIv1.1 detected in firmware.
[   639.669] [    0.000000] psci: SMC Calling Convention v1.5
...
[   848.839] [    0.110786] CPU1: Booted secondary processor 0x0000000001 [0x411fd070]   <- PSCI CPU_ON
...
[  7094.146] [    6.363333] reboot: Power down                                          <- PSCI SYSTEM_OFF
```

The first boot used `secure=on` alone and BL31 printed `SPSR = 0x3c5` here: QEMU has no EL2
unless `virtualization=on` is set, and U-Boot and Linux then ran at EL1 (docs/bugs/boot.md B3).

### U-Boot (BL33): non-secure EL2

```
[   183.847] U-Boot 2026.10 (Dec 04 2026 - 10:26:40 -0800)
[   185.274] DRAM:  1 GiB
[   195.199] using memory 0x7e44d000-0x7f48d000 for malloc()
[   241.703] Core:  51 devices, 14 uclasses, devicetree: board
[   249.583] Flash: 32 MiB
[   448.117] Loading Environment from nowhere...Loading Environment from nowhere... OK
[   473.824] Hit any key to stop autoboot: 0
[   476.196] ## Executing script at 40c00000
[   477.895] chipsim: booti Image@0x42000000 initrd@0x48000000 fdt@7e44aa20
```

U-Boot runs at EL2 (entered with the SPSR above). `devicetree: board` means it did not use a
built-in tree: `board_fdt_blob_setup()` of the qemu-arm board takes the tree at the start of RAM
(`0x40000000`), the one QEMU generated and BL2 patched. U-Boot then relocates itself to the top
of RAM (malloc at `0x7e44d000`) and keeps its copy of that tree at `fdtcontroladdr`
(`0x7e44aa20`). The environment is the built-in default (no flash env); `bootcmd` is
`source 0x40c00000`, so it runs whatever script the launcher put there: here
`boot/uboot/linux.cmd`, which echoes the line above and calls `booti`.

```
[   479.533] ## Loading init Ramdisk from Legacy Image at 48000000 ...
[   480.452]    Data Size:    3712551 Bytes = 3.5 MiB
[   480.703]    Verifying Checksum ... OK
[   520.675] ## Flattened Device Tree blob at 7e44aa20
[   521.555]    Loading Ramdisk to 7d09f000, end 7d429627 ... OK
[   526.284]    Loading Device Tree to 000000007d099000, end 000000007d09e353 ... OK
[   530.718] Starting kernel ...
```

booti checks the initramfs image, copies it and the device tree high in RAM, and fixes up the
tree's `/chosen` (bootargs, `linux,initrd-start/end`). That fixed-up copy at `0x7d099000` is what
Linux receives in x0. The kernel itself runs in place at `0x42000000`.

### Linux: entered at EL2, runs at EL1

```
[   560.447] [    0.000000] Booting Linux on physical CPU 0x0000000000 [0x411fd070]
[   561.894] [    0.000000] KASLR enabled
[   561.981] [    0.000000] Machine model: linux,dummy-virt
[   652.380] [    0.000000] Kernel command line: console=ttyAMA0 earlycon=pl011,0x09000000
[   729.834] [    0.000000] arch_timer: cp15 timer running at 62.50MHz (phys).
[   849.618] [    0.118769] CPU: All CPU(s) started at EL2
[  1172.571] [    0.441853] 9000000.pl011: ttyAMA0 at MMIO 0x9000000 (irq = 14, base_baud = 0) is a PL011 rev1
[  1906.983] [    1.173035] Freeing unused kernel memory: 1984K
[  1912.375] [    1.177031] Run /init as init process
```

`CPU: All CPU(s) started at EL2` is the kernel's own report of the EL it was entered at. The
Cortex-A57 has no VHE, so the kernel installs its hyp stub at EL2 and drops to **EL1** to run
(with KVM configured out, EL2 holds only that stub). `Machine model: linux,dummy-virt` and the
PL011 at `0x9000000` come from QEMU's tree; the cmdline is the one `linux.cmd` set; KASLR got
its seed from the `kaslr-seed` QEMU puts in `/chosen`.

### Userspace: EL0

```
[  2620.788] Starting syslogd: OK
[  2976.424] Starting network: OK
[  3228.470] Starting crond: OK
[  3432.071] CHIPSIM-BOOT-OK 6.18.66-chipsim
[  3525.014] chipsim# uname -a; ...
[  3608.074] Linux chipsim 6.18.66-chipsim #2 SMP PREEMPT Fri Dec  4 11:21:59 PST 2026 aarch64 GNU/Linux
```

Buildroot's `/init` mounts devtmpfs and execs BusyBox init; our inittab
(`boot/rootfs-overlay/etc/inittab`) runs the rc scripts, of which `S99chipsim` mounts debugfs,
runs an optional `/etc/chipsim/rc.local` and prints `CHIPSIM-BOOT-OK <kver>`, then gives a root
shell on ttyAMA0 (prompt `chipsim# `).

### Bare-metal path (results/boot/boot-baremetal-el_probe.log)

```
[   148.996] INFO:    SPSR = 0x3c9
[   550.696] chipsim: go 0x41000000 (bare-metal test, EL2, MMU/caches off)
[   558.674] ## Starting application at 0x41000000 ...
[   559.948] el_probe: CurrentEL=2 MMU=0
[   573.882] ERROR:   QEMU System Power off: with GPIO.
```

`boot/uboot/baremetal.cmd` turns the D- and I-caches off (on arm64 U-Boot `dcache off` also
turns the MMU off) and does `go 0x41000000`. `el_probe` (`boot/tools/el_probe.S`) reads
`CurrentEL` and `SCTLR_EL2.M` and reports EL2 with the MMU off, then calls PSCI SYSTEM_OFF; the
last line is BL31 handling it (TF-A prints its QEMU power-off at ERROR level; it is not a failure).
The ChipSim bare-metal DMA test (`$CHIPSIM_WORK/out/baremetal/chipsim_bm.bin`) runs the same way
with `scripts/run_boot.sh baremetal`; one run of it on this chain ended
`CHIPSIM-BAREMETAL: PASS (32 tests)`.

## Where the device tree comes from

1. QEMU generates it for the `virt` machine (CPUs, GICv3, PL011, PL031, virtio-mmio, PCIe, the
   ChipSim DMA node `dma@b000000` when our QEMU is used) and writes it to `0x40000000`.
2. TF-A BL2 adds `/psci` (method `smc`) in place.
3. U-Boot reads it from `0x40000000` as its own control tree (no tree is built into U-Boot),
   keeps a copy at `fdtcontroladdr`, and `linux.cmd` passes that to `booti`.
4. booti copies it, writes `/chosen` (bootargs, initrd range) and passes the address in x0.
5. Linux reads it (`Machine model: linux,dummy-virt`, `psci: probing for conduit method from DT`).

## Debug kernel (KASAN, DMA-API debug, lockdep)

```
scripts/build_linux.sh debug && scripts/repack_rootfs.sh --kernel debug
boot/tools/stamp_log.py --timeout 300 --out results/boot/boot-linux-debug.log --expect "chipsim# " \
  --send 'uname -r; dmesg | grep -i -e kasan -e "DMA-API" -e lockdep -e "started at"; modprobe dmatest && echo dmatest-loaded; poweroff' \
  --expect "reboot: Power down" -- scripts/run_boot.sh linux --kernel debug
```

From `results/boot/boot-linux-debug.log` (same chain, `Image.debug` 35 MiB, `6.18.66-chipsim-debug`):

```
[  4916.532] [    0.000000] KernelAddressSanitizer initialized (generic)
[  5168.769] [    0.000000] rcu: 	RCU lockdep checking is enabled.
[  5424.453] [    0.035599] Lock dependency validator: Copyright (c) 2006 Red Hat, Inc., Ingo Molnar
[  5846.978] [    0.458186] CPU: All CPU(s) started at EL2
[  6691.330] [    1.301340] DMA-API: preallocated 65536 debug entries
[  6691.330] [    1.301998] DMA-API: debugging enabled by kernel config
[ 22274.106] CHIPSIM-BOOT-OK 6.18.66-chipsim-debug
[ 23519.254] dmatest-loaded
```

QEMU start to shell took 22274 ms (one run, same loaded host), against a median of 3432 ms for
the normal kernel.

## Full log of run 3

`results/boot/boot-linux-3.log`, unedited except that terminal escape sequences (U-Boot's
cursor codes, `ls` colours) are stripped:

```
[    33.102] run_boot: /home/sulla_claw/chipsim/work/out/qemu/bin/qemu-system-aarch64 -machine virt,secure=on,virtualization=on,gic-version=3 -cpu cortex-a57 -smp 2 -m 1024 -nographic -no-reboot -bios /home/sulla_claw/chipsim/work/out/flash.bin -device loader,file=/home/sulla_claw/chipsim/work/out/Image,addr=0x42000000,force-raw=on -device loader,file=/home/sulla_claw/chipsim/work/build/run_boot/a5b4b6709df6-rootfs.cpio.gz.uimg,addr=0x48000000,force-raw=on -device loader,file=/home/sulla_claw/chipsim/work/out/boot-linux.scr,addr=0x40c00000,force-raw=on
[   132.392] NOTICE:  Booting Trusted Firmware
[   132.392] NOTICE:  BL1: v2.16.0(release):v2.16.0
[   132.392] NOTICE:  BL1: Built : 10:28:43, Dec  4 2026
[   132.392] INFO:    BL1: RAM 0xe0ee000 - 0xe0f6000
[   132.392] INFO:    BL1: Loading BL2
[   132.392] INFO:    Loading image id=1 at address 0xe05b000
[   132.392] INFO:    Image id=1 loaded: 0xe05b000 - 0xe062200
[   132.392] NOTICE:  BL1: Booting BL2
[   132.392] INFO:    Entry point address = 0xe05b000
[   132.392] INFO:    SPSR = 0x3c5
[   134.002] NOTICE:  BL2: v2.16.0(release):v2.16.0
[   135.134] NOTICE:  BL2: Built : 10:28:52, Dec  4 2026
[   136.097] INFO:    BL2: Doing platform setup
[   143.108] INFO:    BL2: Loading image id 3
[   145.059] INFO:    Loading image id=3 at address 0xe090000
[   146.928] INFO:    Image id=3 loaded: 0xe090000 - 0xe09c067
[   148.173] INFO:    BL2: Loading image id 5
[   148.901] INFO:    Loading image id=5 at address 0x60000000
[   158.269] INFO:    Image id=5 loaded: 0x60000000 - 0x60170cb8
[   160.352] NOTICE:  BL1: Booting BL31
[   161.184] INFO:    Entry point address = 0xe090000
[   162.317] INFO:    SPSR = 0x3cd
[   165.160] NOTICE:  BL31: v2.16.0(release):v2.16.0
[   168.343] NOTICE:  BL31: Built : 10:28:57, Dec  4 2026
[   168.343] INFO:    GICv3 without legacy support detected.
[   168.343] INFO:    ARM GICv3 driver initialized in EL3
[   168.343] INFO:    Maximum SPI INTID supported: 287
[   168.343] INFO:    BL31: Initializing runtime services
[   168.343] INFO:    BL31: Preparing for EL3 exit to normal world
[   168.794] INFO:    Entry point address = 0x60000000
[   169.705] INFO:    SPSR = 0x3c9
[   183.640] 
[   183.803] 
[   183.847] U-Boot 2026.10 (Dec 04 2026 - 10:26:40 -0800)
[   184.870] 
[   185.274] DRAM:  1 GiB
[   195.199] using memory 0x7e44d000-0x7f48d000 for malloc()
[   241.703] Core:  51 devices, 14 uclasses, devicetree: board
[   249.583] Flash: 32 MiB
[   448.117] Loading Environment from nowhere...Loading Environment from nowhere... OK
[   456.663] In:    serial,usbkbd
[   456.663] Out:   serial,vidconsole
[   456.663] Err:   serial,vidconsole
[   465.529] No USB controllers found
[   465.696] Net:   eth0: virtio-net#32
[   472.465] 
[   473.824] Hit any key to stop autoboot: 0
[   476.196] ## Executing script at 40c00000
[   477.895] chipsim: booti Image@0x42000000 initrd@0x48000000 fdt@7e44aa20
[   479.533] ## Loading init Ramdisk from Legacy Image at 48000000 ...
[   479.730]    Image Name:   chipsim-initramfs
[   479.803]    Created:      2026-12-04  19:23:12 UTC
[   480.065]    Image Type:   AArch64 Linux RAMDisk Image (uncompressed)
[   480.452]    Data Size:    3712551 Bytes = 3.5 MiB
[   480.612]    Load Address: 00000000
[   480.612]    Entry Point:  00000000
[   480.703]    Verifying Checksum ... OK
[   520.675] ## Flattened Device Tree blob at 7e44aa20
[   520.774]    Booting using the fdt blob at 0x7e44aa20
[   521.013] Working FDT set to 7e44aa20
[   521.555]    Loading Ramdisk to 7d09f000, end 7d429627 ... OK
[   526.284]    Loading Device Tree to 000000007d099000, end 000000007d09e353 ... OK
[   526.601] Working FDT set to 7d099000
[   530.718] 
[   530.718] Starting kernel ...
[   530.805] 
[   560.447] [    0.000000] Booting Linux on physical CPU 0x0000000000 [0x411fd070]
[   561.339] [    0.000000] Linux version 6.18.66-chipsim (sulla_claw@WIN-8B63OJHVLIF) (aarch64-linux-gnu-gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0, GNU ld (GNU Binutils for Ubuntu) 2.42) #2 SMP PREEMPT Fri Dec  4 11:21:59 PST 2026
[   561.894] [    0.000000] KASLR enabled
[   561.894] [    0.000000] random: crng init done
[   561.981] [    0.000000] Machine model: linux,dummy-virt
[   562.049] [    0.000000] earlycon: pl11 at MMIO 0x0000000009000000 (options '')
[   562.195] [    0.000000] printk: legacy bootconsole [pl11] enabled
[   565.505] [    0.000000] efi: UEFI not found.
[   573.618] [    0.000000] OF: reserved mem: Reserved memory: No reserved-memory node in the DT
[   579.666] [    0.000000] NUMA: Faking a node at [mem 0x0000000040000000-0x000000007fffffff]
[   580.850] [    0.000000] NODE_DATA(0) allocated [mem 0x7fdf3780-0x7fdf5dff]
[   584.433] [    0.000000] Zone ranges:
[   585.094] [    0.000000]   DMA      [mem 0x0000000040000000-0x000000007fffffff]
[   585.352] [    0.000000]   DMA32    empty
[   585.411] [    0.000000]   Normal   empty
[   585.618] [    0.000000] Movable zone start for each node
[   585.635] [    0.000000] Early memory node ranges
[   585.784] [    0.000000]   node   0: [mem 0x0000000040000000-0x000000007fffffff]
[   586.352] [    0.000000] Initmem setup node 0 [mem 0x0000000040000000-0x000000007fffffff]
[   635.635] [    0.000000] cma: Reserved 32 MiB at 0x000000007b000000
[   639.669] [    0.000000] psci: probing for conduit method from DT.
[   639.669] [    0.000000] psci: PSCIv1.1 detected in firmware.
[   639.669] [    0.000000] psci: Using standard PSCI v0.2 function IDs
[   639.669] [    0.000000] psci: MIGRATE_INFO_TYPE not supported.
[   639.669] [    0.000000] psci: SMC Calling Convention v1.5
[   643.887] [    0.000000] percpu: Embedded 22 pages/cpu s50776 r8192 d31144 u90112
[   646.647] [    0.000000] Detected PIPT I-cache on CPU0
[   648.106] [    0.000000] CPU features: detected: GICv3 CPU interface
[   648.883] [    0.000000] CPU features: detected: Spectre-v2
[   649.142] [    0.000000] CPU features: detected: Spectre-v3a
[   649.585] [    0.000000] CPU features: detected: Spectre-BHB
[   649.857] [    0.000000] CPU features: kernel page table isolation forced ON by KASLR
[   652.380] [    0.000000] CPU features: detected: Kernel page table isolation (KPTI)
[   652.380] [    0.000000] CPU features: detected: ARM erratum 1742098
[   652.380] [    0.000000] CPU features: detected: ARM erratum 832075
[   652.380] [    0.000000] CPU features: detected: ARM errata 1165522, 1319367, or 1530923
[   652.380] [    0.000000] alternatives: applying boot alternatives
[   652.380] [    0.000000] Kernel command line: console=ttyAMA0 earlycon=pl011,0x09000000 
[   654.032] [    0.000000] printk: log buffer data + meta data: 131072 + 458752 = 589824 bytes
[   655.354] [    0.000000] Dentry cache hash table entries: 131072 (order: 8, 1048576 bytes, linear)
[   657.149] [    0.000000] Inode-cache hash table entries: 65536 (order: 7, 524288 bytes, linear)
[   657.612] [    0.000000] software IO TLB: SWIOTLB bounce buffer size adjusted to 1MB
[   657.750] [    0.000000] software IO TLB: area num 2.
[   660.402] [    0.000000] software IO TLB: mapped [mem 0x000000007eb00000-0x000000007ec00000] (1MB)
[   661.746] [    0.000000] Fallback order for Node 0: 0 
[   661.746] [    0.000000] Built 1 zonelists, mobility grouping on.  Total pages: 262144
[   661.880] [    0.000000] Policy zone: DMA
[   662.362] [    0.000000] mem auto-init: stack:all(zero), heap alloc:off, heap free:off
[   676.360] [    0.000000] SLUB: HWalign=64, Order=0-3, MinObjects=0, CPUs=2, Nodes=1
[   688.453] [    0.000000] rcu: Preemptible hierarchical RCU implementation.
[   688.555] [    0.000000] rcu: 	RCU event tracing is enabled.
[   688.750] [    0.000000] rcu: 	RCU restricting CPUs from NR_CPUS=512 to nr_cpu_ids=2.
[   692.417] [    0.000000] 	Trampoline variant of Tasks RCU enabled.
[   692.417] [    0.000000] 	Tracing variant of Tasks RCU enabled.
[   692.417] [    0.000000] rcu: RCU calculated value of scheduler-enlistment delay is 25 jiffies.
[   692.417] [    0.000000] rcu: Adjusting geometry for rcu_fanout_leaf=16, nr_cpu_ids=2
[   692.417] [    0.000000] RCU Tasks: Setting shift to 1 and lim to 1 rcu_task_cb_adjust=1 rcu_task_cpu_ids=2.
[   692.417] [    0.000000] RCU Tasks Trace: Setting shift to 1 and lim to 1 rcu_task_cb_adjust=1 rcu_task_cpu_ids=2.
[   693.363] [    0.000000] NR_IRQS: 64, nr_irqs: 64, preallocated irqs: 0
[   701.490] [    0.000000] GICv3: GIC: Using split EOI/Deactivate mode
[   702.023] [    0.000000] GICv3: 256 SPIs implemented
[   702.109] [    0.000000] GICv3: 0 Extended SPIs implemented
[   704.532] [    0.000000] Root IRQ handler: gic_handle_irq
[   705.055] [    0.000000] GICv3: GICv3 features: 16 PPIs
[   705.345] [    0.000000] GICv3: GICD_CTLR.DS=0, SCR_EL3.FIQ=0
[   706.183] [    0.000000] GICv3: CPU0: found redistributor 0 region 0:0x00000000080a0000
[   714.704] [    0.000000] ITS [mem 0x08080000-0x0809ffff]
[   716.423] [    0.000000] ITS@0x0000000008080000: allocated 8192 Devices @40050000 (indirect, esz 8, psz 64K, shr 1)
[   717.363] [    0.000000] ITS@0x0000000008080000: allocated 8192 Interrupt Collections @40060000 (flat, esz 8, psz 64K, shr 1)
[   717.861] [    0.000000] GICv3: using LPI property table @0x0000000040070000
[   719.181] [    0.000000] GICv3: CPU0: using allocated LPI pending table @0x0000000040080000
[   722.369] [    0.000000] rcu: srcu_init: Setting srcu_struct sizes based on contention.
[   723.410] [    0.000000] clocksource: jiffies: mask: 0xffffffff max_cycles: 0xffffffff, max_idle_ns: 7645041785100000 ns
[   729.834] [    0.000000] arch_timer: cp15 timer running at 62.50MHz (phys).
[   730.150] [    0.000000] clocksource: arch_sys_counter: mask: 0x1ffffffffffffff max_cycles: 0x1cd42e208c, max_idle_ns: 881590405314 ns
[   730.951] [    0.000081] sched_clock: 57 bits at 63MHz, resolution 16ns, wraps every 4398046511096ns
[   745.244] [    0.014344] Console: colour dummy device 80x25
[   748.825] [    0.017973] Calibrating delay loop (skipped), value calculated using timer frequency.. 125.00 BogoMIPS (lpj=250000)
[   749.259] [    0.018564] pid_max: default: 32768 minimum: 301
[   752.287] [    0.021402] LSM: initializing lsm=capability
[   755.235] [    0.024477] VFS: Disk quotas dquot_6.6.0
[   757.239] [    0.024881] VFS: Dquot-cache hash table entries: 512 (order 0, 4096 bytes)
[   757.239] [    0.025762] Mount-cache hash table entries: 2048 (order: 2, 16384 bytes, linear)
[   757.239] [    0.026122] Mountpoint-cache hash table entries: 2048 (order: 2, 16384 bytes, linear)
[   817.301] [    0.086548] rcu: Hierarchical SRCU implementation.
[   817.499] [    0.086850] rcu: 	Max phase no-delay instances is 1000.
[   819.912] [    0.089148] Timer migration: 1 hierarchy levels; 8 children per group; 1 crossnode level
[   824.807] [    0.094009] EFI services will not be available.
[   826.778] [    0.096019] smp: Bringing up secondary CPUs ...
[   848.402] [    0.108473] Detected PIPT I-cache on CPU1
[   848.517] [    0.109585] GICv3: CPU1: found redistributor 1 region 0:0x00000000080c0000
[   848.649] [    0.109957] GICv3: CPU1: using allocated LPI pending table @0x0000000040090000
[   848.839] [    0.110786] CPU1: Booted secondary processor 0x0000000001 [0x411fd070]
[   849.003] [    0.117590] smp: Brought up 1 node, 2 CPUs
[   849.262] [    0.118548] SMP: Total of 2 processors activated.
[   849.618] [    0.118769] CPU: All CPU(s) started at EL2
[   850.119] [    0.119297] CPU features: detected: 32-bit EL0 Support
[   850.298] [    0.119608] CPU features: detected: CRC32 instructions
[   850.638] [    0.119980] CPU features: detected: PMUv3
[   875.106] [    0.141175] alternatives: applying system-wide alternatives
[   904.387] [    0.171432] Memory: 970912K/1048576K available (9216K kernel code, 1046K rwdata, 2876K rodata, 1984K init, 503K bss, 40824K reserved, 32768K cma-reserved)
[   948.776] [    0.218024] devtmpfs: initialized
[   995.792] [    0.265033] posixtimers hash table entries: 1024 (order: 2, 16384 bytes, linear)
[   999.037] [    0.266930] futex hash table entries: 512 (32768 bytes on 1 NUMA nodes, total 32 KiB, linear).
[  1003.664] [    0.272915] 2G module region forced by RANDOMIZE_MODULE_REGION_FULL
[  1012.373] [    0.279816] 0 pages in range for non-PLT usage
[  1015.391] [    0.279897] 520320 pages in range for PLT usage
[  1017.291] [    0.284668] pinctrl core: initialized pinctrl subsystem
[  1031.115] [    0.300401] DMI not present or invalid.
[  1066.858] [    0.336044] NET: Registered PF_NETLINK/PF_ROUTE protocol family
[  1085.785] [    0.353479] DMA: preallocated 128 KiB GFP_KERNEL pool for atomic allocations
[  1087.026] [    0.356279] DMA: preallocated 128 KiB GFP_KERNEL|GFP_DMA pool for atomic allocations
[  1094.109] [    0.363318] DMA: preallocated 128 KiB GFP_KERNEL|GFP_DMA32 pool for atomic allocations
[  1095.626] [    0.364467] audit: initializing netlink subsys (disabled)
[  1104.888] [    0.373302] audit: type=2000 audit(0.304:1): state=initialized audit_enabled=0 res=1
[  1108.149] [    0.377437] hw-breakpoint: found 6 breakpoint and 4 watchpoint registers.
[  1110.832] [    0.380126] ASID allocator initialised with 32768 entries
[  1113.533] [    0.382815] Serial: AMBA PL011 UART driver
[  1172.571] [    0.441853] 9000000.pl011: ttyAMA0 at MMIO 0x9000000 (irq = 14, base_baud = 0) is a PL011 rev1
[  1178.897] [    0.447369] printk: console [ttyAMA0] enabled
[  1180.946] [    0.447369] printk: console [ttyAMA0] enabled
[  1181.734] [    0.450924] printk: legacy bootconsole [pl11] disabled
[  1187.136] [    0.450924] printk: legacy bootconsole [pl11] disabled
[  1229.838] [    0.496725] HugeTLB: registered 1.00 GiB page size, pre-allocated 0 pages
[  1230.137] [    0.496958] HugeTLB: 0 KiB vmemmap can be freed for a 1.00 GiB page
[  1230.324] [    0.497003] HugeTLB: registered 32.0 MiB page size, pre-allocated 0 pages
[  1230.523] [    0.497009] HugeTLB: 0 KiB vmemmap can be freed for a 32.0 MiB page
[  1230.706] [    0.497017] HugeTLB: registered 2.00 MiB page size, pre-allocated 0 pages
[  1230.905] [    0.497022] HugeTLB: 0 KiB vmemmap can be freed for a 2.00 MiB page
[  1231.103] [    0.497029] HugeTLB: registered 64.0 KiB page size, pre-allocated 0 pages
[  1231.342] [    0.497035] HugeTLB: 0 KiB vmemmap can be freed for a 64.0 KiB page
[  1249.623] [    0.517080] iommu: Default domain type: Translated
[  1249.765] [    0.517148] iommu: DMA domain TLB invalidation policy: strict mode
[  1253.256] [    0.519948] pps_core: LinuxPPS API ver. 1 registered
[  1253.416] [    0.519989] pps_core: Software ver. 5.3.6 - Copyright 2005-2007 Rodolfo Giometti <giometti@linux.it>
[  1253.656] [    0.520074] PTP clock support registered
[  1253.777] [    0.520216] EDAC MC: Ver: 3.0.0
[  1253.875] [    0.522488] scmi_core: SCMI protocol bus registered
[  1273.750] [    0.539662] vgaarb: loaded
[  1273.750] [    0.542576] clocksource: Switched to clocksource arch_sys_counter
[  1361.805] [    0.629282] NET: Registered PF_INET protocol family
[  1368.968] [    0.633929] IP idents hash table entries: 16384 (order: 5, 131072 bytes, linear)
[  1382.132] [    0.646674] tcp_listen_portaddr_hash hash table entries: 512 (order: 1, 8192 bytes, linear)
[  1382.522] [    0.646879] Table-perturb hash table entries: 65536 (order: 6, 262144 bytes, linear)
[  1383.525] [    0.646966] TCP established hash table entries: 8192 (order: 4, 65536 bytes, linear)
[  1383.963] [    0.647268] TCP bind hash table entries: 8192 (order: 6, 262144 bytes, linear)
[  1384.746] [    0.648809] TCP: Hash tables configured (established 8192 bind 8192)
[  1386.128] [    0.651907] UDP hash table entries: 512 (order: 3, 32768 bytes, linear)
[  1386.128] [    0.652429] UDP-Lite hash table entries: 512 (order: 3, 32768 bytes, linear)
[  1386.128] [    0.655073] NET: Registered PF_UNIX/PF_LOCAL protocol family
[  1388.917] [    0.656700] PCI: CLS 0 bytes, default 64
[  1398.077] [    0.663955] Unpacking initramfs...
[  1401.423] [    0.669489] Initialise system trusted keyrings
[  1409.262] [    0.675427] workingset: timestamp_bits=42 max_order=18 bucket_order=0
[  1413.429] [    0.682314] squashfs: version 4.0 (2009/01/31) Phillip Lougher
[  1417.650] [    0.685274] 9p: Installing v9fs 9p2000 file system support
[  1497.474] [    0.764772] Key type asymmetric registered
[  1497.474] [    0.764870] Asymmetric key parser 'x509' registered
[  1497.576] [    0.765343] Block layer SCSI generic (bsg) driver version 0.4 loaded (major 249)
[  1497.708] [    0.765586] io scheduler mq-deadline registered
[  1497.843] [    0.765693] io scheduler kyber registered
[  1497.966] [    0.766195] io scheduler bfq registered
[  1508.380] [    0.773932] pci-host-generic 4010000000.pcie: host bridge /pcie@10000000 ranges:
[  1509.425] [    0.775398] pci-host-generic 4010000000.pcie:       IO 0x003eff0000..0x003effffff -> 0x0000000000
[  1509.937] [    0.776099] pci-host-generic 4010000000.pcie:      MEM 0x0010000000..0x003efeffff -> 0x0010000000
[  1510.201] [    0.776204] pci-host-generic 4010000000.pcie:      MEM 0x8000000000..0xffffffffff -> 0x8000000000
[  1510.442] [    0.777098] pci-host-generic 4010000000.pcie: Memory resource size exceeds max for 32 bits
[  1510.717] [    0.778083] pci-host-generic 4010000000.pcie: ECAM at [mem 0x4010000000-0x401fffffff] for [bus 00-ff]
[  1517.391] [    0.782249] pci-host-generic 4010000000.pcie: PCI host bridge to bus 0000:00
[  1517.611] [    0.782839] pci_bus 0000:00: root bus resource [bus 00-ff]
[  1517.839] [    0.782934] pci_bus 0000:00: root bus resource [io  0x0000-0xffff]
[  1518.016] [    0.782980] pci_bus 0000:00: root bus resource [mem 0x10000000-0x3efeffff]
[  1518.228] [    0.782991] pci_bus 0000:00: root bus resource [mem 0x8000000000-0xffffffffff]
[  1518.436] [    0.784807] pci 0000:00:00.0: [1b36:0008] type 00 class 0x060000 conventional PCI endpoint
[  1529.759] [    0.795578] pci 0000:00:01.0: [1af4:1000] type 00 class 0x020000 conventional PCI endpoint
[  1529.842] [    0.797950] pci 0000:00:01.0: BAR 0 [io  0x1000-0x101f]
[  1529.932] [    0.798054] pci 0000:00:01.0: BAR 1 [mem 0x10000000-0x10000fff]
[  1530.103] [    0.798095] pci 0000:00:01.0: BAR 4 [mem 0x10004000-0x10007fff 64bit pref]
[  1530.303] [    0.798182] pci 0000:00:01.0: ROM [mem 0x10040000-0x1007ffff pref]
[  1538.679] [    0.805233] pci 0000:00:01.0: ROM [mem 0x10000000-0x1003ffff pref]: assigned
[  1538.778] [    0.805542] pci 0000:00:01.0: BAR 4 [mem 0x8000000000-0x8000003fff 64bit pref]: assigned
[  1541.647] [    0.808430] pci 0000:00:01.0: BAR 1 [mem 0x10040000-0x10040fff]: assigned
[  1541.758] [    0.809442] pci 0000:00:01.0: BAR 0 [io  0x1000-0x101f]: assigned
[  1541.917] [    0.809922] pci_bus 0000:00: resource 4 [io  0x0000-0xffff]
[  1542.097] [    0.809972] pci_bus 0000:00: resource 5 [mem 0x10000000-0x3efeffff]
[  1544.366] [    0.809984] pci_bus 0000:00: resource 6 [mem 0x8000000000-0xffffffffff]
[  1581.336] [    0.842193] Serial: 8250/16550 driver, 4 ports, IRQ sharing enabled
[  1620.384] [    0.883088] loop: module loaded
[  1620.384] [    0.884835] tun: Universal TUN/TAP device driver, 1.6
[  1649.554] [    0.916928] VFIO - User Level meta-driver version: 0.3
[  1678.022] [    0.928389] rtc-pl031 9010000.pl031: registered as rtc0
[  1678.179] [    0.929202] rtc-pl031 9010000.pl031: setting system clock to 2026-12-04T19:23:27 UTC (1796412207)
[  1678.412] [    0.945220] SMCCC: SOC_ID: ARCH_SOC_ID not implemented, skipping ....
[  1697.588] [    0.964067] hw perfevents: enabled with armv8_pmuv3 PMU driver, 7 (0,8000003f) counters available
[  1722.328] [    0.969602] NET: Registered PF_PACKET protocol family
[  1722.328] [    0.972758] 9pnet: Installing 9P2000 support
[  1722.328] [    0.978855] Key type dns_resolver registered
[  1749.333] [    1.016247] registered taskstats version 1
[  1757.196] [    1.019247] Loading compiled-in X.509 certificates
[  1757.196] [    1.021927] Freeing initrd memory: 3624K
[  1809.793] [    1.070000] Demotion targets for Node 0: null
[  1820.414] [    1.084951] clk: Disabling unused clocks
[  1820.414] [    1.085214] PM: genpd: Disabling unused power domains
[  1906.983] [    1.173035] Freeing unused kernel memory: 1984K
[  1912.375] [    1.177031] Run /init as init process
[  2583.383] Saving 256 bits of creditable seed for next boot
[  2620.788] Starting syslogd: OK
[  2685.615] Starting klogd: OK
[  2754.861] Running sysctl: OK
[  2976.424] Starting network: OK
[  3228.470] Starting crond: OK
[  3432.071] CHIPSIM-BOOT-OK 6.18.66-chipsim
[  3525.014] chipsim# uname -a; cat /proc/cmdline; dmesg | grep -e "started at" -e "psci:" -e
[  3568.443]  "Machine model"; poweroff
[  3608.074] Linux chipsim 6.18.66-chipsim #2 SMP PREEMPT Fri Dec  4 11:21:59 PST 2026 aarch64 GNU/Linux
[  3645.018] console=ttyAMA0 earlycon=pl011,0x09000000 
[  3687.231] [    0.000000] Machine model: linux,dummy-virt
[  3689.570] [    0.000000] psci: probing for conduit method from DT.
[  3689.570] [    0.000000] psci: PSCIv1.1 detected in firmware.
[  3690.138] [    0.000000] psci: Using standard PSCI v0.2 function IDs
[  3690.138] [    0.000000] psci: MIGRATE_INFO_TYPE not supported.
[  3690.645] [    0.000000] psci: SMC Calling Convention v1.5
[  3692.537] [    0.118769] CPU: All CPU(s) started at EL2
[  3794.891] chipsim# Stopping crond: stopped /usr/sbin/crond (pid 91)
[  4006.829] OK
[  4154.940] Stopping network: [    3.617904] hrtimer: interrupt took 19825904 ns
[  4506.059] OK
[  4656.662] Stopping klogd: stopped /sbin/klogd (pid 69)
[  4706.202] OK
[  4803.062] Stopping syslogd: stopped /sbin/syslogd (pid 65)
[  4843.148] OK
[  4968.347] Seeding 256 bits and crediting
[  4974.956] Saving 256 bits of creditable seed for next boot
[  5077.865] umount: devtmpfs busy - remounted read-only
[  5082.606] The system is going down NOW!
[  5083.416] Sent SIGTERM to all processes
[  6087.679] Sent SIGKILL to all processes
[  6087.710] Requesting system poweroff
[  7094.146] [    6.363333] reboot: Power down
[  7112.108] ## stamp_log: done (rc=0)
```
