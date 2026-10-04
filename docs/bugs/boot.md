# Boot chain: bugs found and fixed

Real problems hit while building the boot chain (`boot/`, `scripts/build_{tfa,uboot,linux,rootfs}.sh`,
`scripts/run_boot.sh`). Symptom, how it was caught, root cause, fix.

## B1. Buildroot refuses to start on the WSL build host

- **Symptom:** `scripts/build_rootfs.sh` stopped right after `defconfig` with
  `Your PATH contains spaces, TABs, and/or newline (\n) characters. This doesn't work.`
  (`support/dependencies/dependencies.mk:27`).
- **Caught by:** the first build run (log `$CHIPSIM_WORK/build/logs/buildroot.log`).
- **Root cause:** WSL appends the Windows `PATH` (`/mnt/c/Program Files/...`) to the Linux
  `PATH`; Buildroot's dependency check rejects any whitespace in `PATH`.
- **Fix:** `build_rootfs.sh` drops `PATH` entries that contain whitespace or live under `/mnt/`
  before calling Buildroot. No effect on a plain Ubuntu machine or CI.

## B2. TF-A build fails: `contrib/dtc/libfdt/Makefile.libfdt: No such file or directory`

- **Symptom:** `scripts/build_tfa.sh` stopped at once with
  `make: *** No rule to make target 'contrib/dtc/libfdt/Makefile.libfdt'`.
- **Caught by:** the first TF-A build (log `$CHIPSIM_WORK/build/logs/tf-a.log`).
- **Root cause:** since TF-A moved libfdt (and other third-party code) into git submodules under
  `contrib/`, a plain `git clone --depth 1` leaves those directories empty.
- **Fix:** `boot/lib.sh fetch` now runs `git submodule update --init --depth 1 --recursive` for any
  checkout with a `.gitmodules`, and treats a checkout with uninitialised submodules as not done.

## B3. U-Boot and Linux ran at EL1 instead of EL2

- **Symptom:** the first full boot reached the shell, but BL31's hand-off line said
  `SPSR = 0x3c5` (M[3:0] = 0b0101, EL1h) for BL33 at `0x60000000`, and Linux printed
  `CPU: All CPU(s) started at EL1`. The spec for the platform is U-Boot at EL2 and the
  bare-metal test entered at EL2.
- **Caught by:** reading the annotated boot log for docs/BOOT.md (SPSR decode).
- **Root cause:** QEMU `virt` only implements EL2 when the machine is given
  `virtualization=on`. With `secure=on` alone the CPU has EL3 and EL1 only, so TF-A
  (correctly) enters the normal world at the highest non-secure EL that exists, EL1.
- **Fix:** `scripts/run_boot.sh` now uses `-machine virt,secure=on,virtualization=on,gic-version=3`.
  Re-run: BL31 prints `SPSR = 0x3c9` (EL2h) and Linux prints `CPU: All CPU(s) started at EL2`.
