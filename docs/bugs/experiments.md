# Experiments: findings while running `experiments/`

Area: `experiments/`, `RESULTS.md`. Problems in other components that the experiments exposed
are recorded here with their evidence; nothing was changed outside `experiments/`.

## X1. QEMU's vector-platform RAM is not zero at start: the `virt` device tree sits at 0x4000_0000

- **Symptom:** experiment 1 on the build host (`python3 -m experiments.exp1_agreement --count
  2500 --seed 2027 -j 3`, 5 models, 2529 vectors): 2 vectors diverge, qemu only, memory only.
  - `rand_single_s2027_01345`, op 29 `MR 0x40000ff8 0x11`: qemu reads
    `0000000c0000000076697274696f2c6d6d` (ASCII `...virtio,mm`), spec-py, sc-lt, sc-at and rtl
    read 17 zero bytes.
  - `rand_single_s2027_00908`, op 132 `MR 0x40001020 0x198`: qemu hash 0xca7057efa543c728,
    the four other models 0x71471b2cb4163d7a.
  Every register value, irq edge and time in both vectors agrees on all five models.
- **Caught by:** the cross-check (experiment 1, build host, results in
  `results/experiments/exp1-run-s2027-n2500/crosscheck/divergences/000{0..3}_*`).
- **Evidence:** a three-line probe vector (`MR 0x40000000 0x10`, `MR 0x40001000 0x40`,
  `MR 0x40100000 0x10`) on `qemu/run_vec.py` returns `d00dfeed00100000...` at 0x40000000 (the
  FDT magic; QEMU's arm `virt` board writes its generated device tree at the base of RAM even
  under `-accel qtest`) and device-tree strings at 0x40001000; zeros at 0x40100000. spec-py
  returns zeros at all three. In both diverging vectors the MR covers bytes inside the first
  8 KiB of RAM that no op of the vector ever wrote (a descriptor that failed, or the tail past a
  short copy), so the result is the platform's initial RAM content.
- **Root cause:** a contract gap. `docs/CONTRACT.md` defines the vector platform (RAM at
  0x4000_0000, 128 MiB) but not the initial RAM contents. spec-py, SystemC and the RTL bench
  start from zeroed RAM; the QEMU runner's RAM starts with the DTB. The generator (and the
  expectation sidecars, computed on the spec model) assume zero.
- **Not fixed here** (not this area). Two possible fixes, for the owners: (a) CONTRACT says RAM
  starts zeroed, and `qemu/run_vec.py` clears the DTB region (or all touched RAM) before the
  first op; or (b) CONTRACT says initial RAM is undefined, and the generator never issues `MR`
  over bytes no op has written. Rare in practice: 2 of 2500 random vectors (0 of the 29
  directed); the 10,029-vector Mac run had no qemu, so it could not see it.

## X3. Ladder stage 4 failed once in 20 runs: the abort test did not catch its copy mid-flight

- **Symptom:** experiment 4 (`python3 -m experiments.exp4_ladder --runs 20`, build host), run 10
  (`results/ladder/20261204T203141Z`): stage `linux` failed, every other stage and the other 19
  runs passed. Reason: `abort test: dma0chan0: FAIL not caught mid-flight: status 1 residue 0
  after 0 us; ch0 counter change {'transfers': 1, 'errors': 0, 'aborts': 0}, want 1 transfer,
  1 abort`. Channels 1-3 passed in the same run (aborted at 98432, 52864, 82816 of 4194304
  bytes). dmatest itself passed.
- **Caught by:** the ladder (stage 4), triage `results/ladder/20261204T203141Z/linux/triage.md`.
- **Likely cause (not proven):** the same race as baremetal.md BM3. The abort test submits a
  4 MiB copy (11.8 ms of model time, driver/README.md) and polls until the residue drops below
  `len`. Stage 4 boots QEMU without `-icount`, so the model's virtual clock follows host time;
  if the guest vCPU is descheduled for more than ~12 ms between the submit and its first poll,
  the copy is already complete (`residue 0 after 0 us`) and there is nothing to abort. The test
  reports that as a failure rather than a lost race. The host was shared (load average 1.8).
- **Not fixed here.** Options for the driver/harness owners: run stage 4 with `-icount
  shift=0` as the bare-metal stage does (harness.md H6), or have the abort test retry a lost
  race as the bare-metal test does (baremetal.md BM3).

## X2. Measurement notes (not bugs, but they shape the numbers)

- **`wall_s` does not mean the same thing in every runner.** `chipsim_sc_vec` (systemc/README.md)
  and `vectors/execute.py` time the op loop only; `chipsim_rtl_vec` starts its clock before
  building the simulator; `qemu/run_vec.py` starts it before launching QEMU, so its `wall_s`
  includes QEMU start-up and the qtest/QMP handshake. CONTRACT.md only says "host seconds for
  the run". Experiment 2 measures that start-up with an empty vector (median 0.045 s on the
  build host) and reports qemu both raw and with it subtracted.
- **`--bench` vectors START several channels with consecutive writes at one instant.** On the
  RTL each write after the first costs one bus cycle (rtl/README.md), which the generator's
  one-write-per-instant rule exists to avoid. On every bench workload measured (experiments 2
  and 3, 1 to 4 channels) sc-at and rtl still agree to the nanosecond on every channel's
  completion time, so it did not matter here; it would for a workload whose result depends on
  which channel's first fetch wins the bus.
- **The first full experiment-2 run on the build host was discarded:** the SystemC binary was
  rebuilt (sc-at arbitration fix, systemc.md S5) while it ran, so its rows came from two
  binaries. The published run started after the rebuild.
