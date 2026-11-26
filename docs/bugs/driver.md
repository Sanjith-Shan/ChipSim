# Linux driver: bugs found and fixed

Area: `driver/` (the `chipsim-dma` dmaengine driver and its test tooling),
`scripts/build_driver.sh`, `scripts/run_dmatest.sh`. Symptom, how it was caught, root cause, fix.

## D1. Console driver never saw a command finish (every guest command timed out)

- **Symptom:** the first `run_dmatest.sh` session booted to `CHIPSIM-BOOT-OK`, the guest ran
  every command (`@@B` / `@@E=0@@` visible in `console.log`), but `dmatest_console.py` timed
  out waiting for each one and gave up after 128 s.
- **Caught by:** smoke run of `run_dmatest.sh` on the distro QEMU (no DMA device), reading
  `console.log`.
- **Root cause:** the serial console ends lines with `\r\r\n` (tty `ONLCR` turns the shell's
  `\r\n` into `\r\r\n`); the begin-marker pattern was `@@B\r?\n`, which allows only one `\r`.
  The retry loop around the first command would also have let a late reply to an earlier
  command satisfy a later one.
- **Fix:** the marker pattern accepts any number of `\r`, and every command gets its own
  numbered markers (`@@B<n>`, `@@E<n>=rc@@`), so replies cannot be mismatched.

## D2. Guest helper reported the driver's `module` link as a bound device

- **Symptom:** `/root/chipsim-dmatest device` printed `module` (and exited 1) on a boot where
  no ChipSim DMA device exists.
- **Caught by:** the same smoke run (`console.log`).
- **Root cause:** the helper listed every symlink in `/sys/bus/platform/drivers/chipsim-dma/`;
  that directory also holds the `module` link. A trailing `[ -e ] && basename` also made the
  loop's exit status 1 when the last entry did not match.
- **Fix:** a bound device is an entry with a `driver` link; `if ...; then ...; fi` in loops.

## D3. Fault-injection run: transfers "lost" for 5 s on a channel shared by several threads

- **Symptom:** `run_dmatest.sh normal --fault desc:5` (QEMU injects a bus error on 5 % of
  descriptor fetches) failed in 3 of 4 runs. Each time 1-3 dmatest tests on channel 0 ended
  `'test timed out'` in the 4-threads-on-one-channel pass. The driver counted them neither as
  completed nor as failed, and `PERF_BYTES` exceeded the driver's byte count by exactly the
  timed-out lengths (e.g. 0x3b38 + 0x2ae8 = 26144 bytes), so the hardware had copied them.
  Never seen without fault injection (0 of 4 runs).
- **Caught by:** the fault-injection mode of `run_dmatest.sh` (its check that dmatest
  failures equal the driver's error count). Diagnosed with a QEMU trace
  (`--qemu-args "-trace chipsim_dma_* ..."`).
- **Root cause:** test design, not the driver or the model. A dmatest thread that ends with
  `failed_tests > 0` calls `dmaengine_terminate_sync()` on its channel
  (`drivers/dma/dmatest.c`, end of `dmatest_func`), which also kills the transfers that the
  other threads on that channel have in flight; those then time out. Without injected
  failures no thread ends with failures, so it never happens. The trace also showed the
  driver taking the documented abort-vs-completion race correctly: the chain finished before
  the `ABORT` write, `ABORT` was ignored (spec 4.4), and `terminate_all` cleared the stale
  `DONE` (`IRQ_STATUS <- 0x00010101`) before the next `START`.
- **Fix:** fault mode runs only the passes with one thread per channel.

## D4. Fault-injection run: dmatest summary lines missing

- **Symptom:** with `--fault src:1` / `dst:1`, some passes reported fewer dmatest summary lines
  than threads, and dmatest failures did not add up to the driver's error count; every number
  was in fact correct once all summaries were found.
- **Caught by:** the summary-count check, then comparing `console.log` with `dmesg.txt`.
- **Root cause:** two separate problems. (1) For every failed test, dmatest logs up to 32
  "not copied" lines; with hundreds of failures the 128 KiB printk ring wrapped and earlier
  summary lines were gone, which also broke the "new lines since the last pass" counting.
  (2) dmatest's `wait` parameter returns once no thread is *running*, and counts a thread
  that has not been scheduled yet (`pending`) as not running, so a pass can end before a
  thread has even started.
- **Fix:** the guest helper drains `dmesg -c` into `/root/dmesg.log` as it goes (the final
  `dmesg.txt` is that file), the kernel boots with `log_buf_len=8M`, and `run` waits for one
  summary line per thread (up to 120 s) after `wait`, printing only that pass's lines.

## D5. Debug-kernel run failed on its own DMA-API debug banner

- **Symptom:** the first `run_dmatest.sh debug` passed every dmatest thread (1266 tests,
  0 failures) but exited 1 with "2 kernel splat lines": `DMA-API: preallocated 65536 debug
  entries` and `DMA-API: debugging enabled by kernel config`.
- **Caught by:** the dmesg splat check, first run on `Image.debug`.
- **Root cause:** the check matched any line containing `DMA-API`, including the two
  informational lines `CONFIG_DMA_API_DEBUG` prints at boot. Real DMA-API reports look different
  (`DMA-API: <dev>: device driver ...` followed by a `WARNING:`).
- **Fix:** those two banner lines are allow-listed; every other `DMA-API` line still fails
  the run.

## D6. Kernel version in summary.json truncated to "6."

- **Symptom:** one run reported `kernel 6.` instead of `6.18.66-chipsim`.
- **Caught by:** reading the run report (a 50-iteration check run of the abort test).
- **Root cause:** `CHIPSIM-BOOT-OK (\S+)` matched as soon as part of the line had arrived on
  the console; pexpect returns the shortest match available in the buffer at that moment.
- **Fix:** the pattern requires the end of the line (`CHIPSIM-BOOT-OK (\S+)\r*\n`).

## D7. Abort test failed when its copy finished before the test looked (flaky on a loaded host)

- **Symptom:** ladder stage 4 failed in 1 of 20 consecutive runs. The abort test reported
  `not caught mid-flight` on one channel: its 4 MiB copy (11.8 ms of guest time) was already
  `DMA_COMPLETE` at the first `tx_status` poll. Logged as X3 in `docs/bugs/experiments.md`.
- **Caught by:** the ladder-reliability experiment (20 consecutive ladder runs).
- **Root cause:** stage 4 runs QEMU without `-icount`, so guest time follows the host clock,
  including while the vCPU thread is descheduled. On a loaded host the vCPU can stall longer
  than the whole copy. Such an attempt shows nothing about the driver, either way. The test
  treated it as a failure. It also had no way to tell "the chain finished just before the
  `ABORT`" (legal, spec 4.4) apart from a broken abort.
- **Fix:**
  - An attempt where the copy completed before `terminate` is INCONCLUSIVE: complete at the
    first poll, or a destination fully copied.
  - It is retried with a longer copy: 8 MiB (23.6 ms of guest time), then the 12 MiB cap
    (35.4 ms), at most 4 attempts.
  - The buffers moved from `alloc_pages` (4 MiB max) to `dma_alloc_coherent` (CMA, 32 MiB).
  - Attempts and inconclusive counts are on each PASS/FAIL line and in `summary.json`.
  - It is a FAIL only if every attempt was inconclusive (message "inconclusive: ...") or a
    real check fails.
  - The counter check allows one extra transfer per inconclusive attempt.
