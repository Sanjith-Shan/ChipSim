# Harness: bugs found and fixed

Area: `harness/` (ladder, launcher, triage, build, inject), `.github/workflows/`, `Makefile`.
Each entry: symptom, which layer caught it, root cause, fix. Bugs the harness found in other
components are listed too, with the component named.

## H1. Every host-side stage died with `TypeError: can't concat NoneType to bytes`

- **Symptom:** the first `python -m harness run spec` on the build host reported
  `ERROR harness exception: TypeError: can't concat NoneType to bytes` for a stage whose
  commands were fine.
- **Caught by:** the ladder's own exception guard (a stage that raises becomes an ERROR result
  with `harness-exception.txt`, so the summary still got written).
- **Root cause:** `run_logged` read the child's stdout through a text-mode `TextIOWrapper`
  after `os.set_blocking(fd, False)`. When no data is ready the raw read returns `None`, and
  CPython's `TextIOWrapper.read()` then fails inside its own buffer concatenation.
- **Fix:** read the pipe with `selectors` + `os.read()` on the raw fd (bytes, decoded per
  chunk); the same change in the QEMU launcher. Covered by `test_qemu_launcher.py`.

## H2. Smoke stage "passed" zero tests: qtest path filter matched nothing

- **Symptom:** `chipsim-dma-test --tap -p /chipsim-dma/reset-values -p /chipsim-dma/single`
  printed `1..0` and exited 0.
- **Caught by:** the smoke stage's own sanity check (`expected 2 tests, TAP reported 0`), which
  refuses to count an empty TAP plan as a pass.
- **Root cause:** `qtest_add_func()` registers tests under the target architecture, so the
  GLib paths are `/aarch64/chipsim-dma/<name>`. `qemu/README.md` documents
  `-p /chipsim-dma/<name>`, which selects nothing. (Documentation issue in `qemu/`, reported.)
- **Fix:** the harness uses `/aarch64/chipsim-dma/reset-values` and `/aarch64/chipsim-dma/single`.

## H3. Triage put a BL31 PC inside bl1.elf

- **Symptom:** the first real triage bundle (bare metal stopped mid-run) symbolized the
  secondary CPU's PC `0x0e090d38` as `__TEXT_END__()+0xe08bd38 [bl1.elf]`.
- **Caught by:** reading the first real `triage.md` (bundle from a live run on the build host).
- **Root cause:** an image's address span was min..max of *all* its `nm` symbols. TF-A BL1
  runs from ROM at 0 but its BSS lives in secure SRAM next to BL2/BL31, so BL1's span covered
  BL31's code.
- **Fix:** spans use text symbols only (plus 64 KiB for the last function), and when several
  images still cover an address the nearest symbol wins. Now `psci`-side code resolves to
  `bl31.elf`. Regression test: `test_triage.py::test_bl1_bss_does_not_swallow_bl31`.

## H4. (qemu) Installed QEMU aborted at start: duplicate property `chipsim-dma`

- **Symptom:** every guest and qtest run died immediately:
  `qemu-system-aarch64: attempt to add duplicate property 'chipsim-dma' to object (type 'virt-11.1-machine')`.
- **Caught by:** ladder stage 1 (`smoke`): `qtest aborted after 0 ok`; the same abort in a
  manual `scripts/run_boot.sh baremetal`.
- **Root cause:** `$CHIPSIM_WORK/out/qemu` was built from an earlier version of patch 0002 that
  added the device as a machine child named `chipsim-dma`, the same name as the machine's
  on/off property. The patch in the repo already used `chipsim-dma0`, but the binary had not
  been rebuilt from it (`src/qemu/hw/arm/virt.c` still had the old name).
- **Fix:** `python -m harness build qemu` (content hash of `qemu/patches` differs from the
  stamp, so it rebuilds). This is the case input-hash staleness exists for.

## H5. Triage lost the exception level on QEMU 11 (`EL?` in the diagnosis)

- **Symptom:** the first triage bundle from our QEMU 11 build said `stopped after the failure at
  EL? in try_psci_off()+0x34 baremetal/power.c:50`, with an empty PSTATE column.
- **Caught by:** reading the bundle of a real bare-metal failure (H6).
- **Root cause:** QEMU 11 prints `PSTATE=0000000060000249 -ZC- NS EL2h` (64-bit, 16 hex
  digits); the parser was written against QEMU 8.2's 8-digit form.
- **Fix:** accept 8 to 16 digits; regression test `test_pstate_qemu11_is_64_bit`.

## H6. Bare-metal stage failed 6/32 tests: QEMU run without `-icount`

- **Symptom:** `CHIPSIM-BAREMETAL: FAIL (6/32); first failure error_codes: completed part: byte 8
  of 64 differs: 0xee, expected 0xeb` (plus abort/soft-reset tests), while `boot` passed.
- **Caught by:** ladder stage 2 (`baremetal`), triage bundle with the DMA trace tail.
- **Root cause:** the abort and soft-reset tests race the engine in virtual time and need the
  virtual clock tied to executed instructions (`-icount shift=0`, as `baremetal/run.sh` does);
  `scripts/run_boot.sh baremetal` does not add it, and neither did the stage.
- **Fix:** the stage always passes `-icount shift=0` (QEMU merges a repeated `-icount`, checked
  on the build host, so it stays correct if run_boot.sh adds it by default). Then 32/32 pass.

## H7. (qemu) qtest `test_chain` failed on the good build

- **Symptom:** `ERROR:chipsim-dma-test.c:370:test_chain: 'irq(&d, 0)' should be FALSE`; the
  qtest binary aborts after 3 passing tests, so 15 tests never run.
- **Caught by:** ladder stage 1b (`qtest`), every run since QEMU was rebuilt (H4).
- **Root cause (analysis, not fixed here):** the test acknowledges `DESC[0]` with a W1C at the
  same virtual instant the device set it, then expects the line low. REGISTERS.md 4.4 says set
  wins over clear at the same instant, which is what the model does, so the test contradicts
  the spec (or the spec needs to say whether "the same instant" covers a set that already
  happened earlier in that instant). Reported to the QEMU owner, who fixed it on their side;
  after `harness build qemu` picked up the change, `harness run qtest` passes 18/18.
- **Effect on the harness:** `inject` treats `qtest` as failing on the baseline (tolerated), so
  mutants are attributed to the next stage that catches them.

## H8. A killed harness left its child running (an orphaned dmatest session)

- **Symptom:** after stopping an `inject` run with SIGTERM, `dmatest_console.py` and a mutant
  QEMU kept running on the build host.
- **Caught by:** checking the process table after the stop.
- **Root cause:** the children run in their own process group (so a timeout can kill the
  whole tree), which also means a signal to the harness never reached them, and SIGTERM
  skipped every cleanup path.
- **Fix:** SIGTERM becomes `SystemExit`; `run_logged` kills its child group on any exception,
  and live QEMU launcher runs are killed at exit (`atexit`).
