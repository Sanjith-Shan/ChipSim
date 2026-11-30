# ChipSim: results

Five experiments on the ChipSim virtual platform: one DMA engine modelled five ways (`spec-py`
executable spec, `qemu` device model, SystemC TLM-2.0 `sc-lt` and `sc-at`, Verilated `rtl`),
the TF-A / U-Boot / Linux boot chain and a Linux dmaengine driver, all on QEMU. Nothing here ran
on silicon or an FPGA. Every timing number compares models with each other and with the spec
(`docs/REGISTERS.md` 5); "rtl" means the cycle-accurate SystemVerilog model under Verilator,
not hardware.

Every number below is printed by `python3 -m experiments.tables <expN> experiments/data/<file>.json`
from a JSON that the named script wrote; the command that regenerates the JSON is given with
each table. Two hosts were used, and no table mixes them:

- **build host**: AMD Ryzen 3 4300U (4 cores), Ubuntu 24.04 under WSL2 (kernel
  6.6.87.2-microsoft-standard-WSL2), shared with other build agents. All wall-clock numbers come
  from here. Run from a Mac as `tools/wsl '<command>'` (docs/CONTRACT.md).
- **Mac**: Apple M3 Pro, macOS 26, native builds of spec-py, sc-lt, sc-at and rtl (no QEMU).
  Used only for simulated-time and functional results.

## Summary

| # | Question | Headline | Host |
|---|---|---|---|
| 1 | Do the five models agree? | 2529 vectors x 5 models: 0 divergences (first run: 2 qemu-only memory divergences -> [X1](docs/bugs/experiments.md), fixed as qemu.md Q5 -> re-run clean); 10,029 vectors x 4 models: 0 divergences; coverage 97/97 bins. The cross-check found 12 real problems while the project was built | build host; Mac |
| 2 | What does speed cost in accuracy? | sc-lt is 15x faster than rtl on the large uncontended copy at 0 cycles error; on 4 contended channels every reference-timing model (spec-py, qemu, sc-lt) finishes 75.0% early, sc-at matches rtl to 0 cycles at 10.9x rtl's speed | build host |
| 3 | Does adding channels raise throughput? | No: one channel already keeps the shared bus 97.3-99.99% busy; 1 -> 4 channels adds 0.01-2.74%. Burst length and latency decide throughput (23.5 to 374.7 MB/s); sc-at matched rtl on all 500 channel completions, exactly | Mac (simulated time) |
| 4 | Is the bring-up ladder reliable, and does it localize faults? | 20/20 ladders end to end on the final tree (27.5 s each on average, 25.5 to 31.5 s). Two earlier series were 19/20 each, and each failure was a real tooling bug the experiment found and that was then fixed: a stage-4 abort-test race ([X3](docs/bugs/experiments.md) -> driver.md D7) and a harness false failure in `baremetal` ([X4](docs/bugs/experiments.md)). 6/6 planted model bugs caught by qtest in 1.9-2.8 s; 3/3 device-fault storms caught by bare metal in 64.5-80.0 s | build host |
| 5 | Does real software run cleanly on the platform? | 15,825 dmatest tests on the normal and debug (KASAN, DMA-API debug, lockdep) kernels: 0 failures, 0 splats, 24/24 mid-copy aborts correct; under fault injection 854 of 3031 tests fail, each matched by one driver error. Boot to shell: 2732 ms median of 5 (host clock) | build host |

## 1. Model agreement

**Question.** Given identical stimulus, do the five models produce the same register values,
memory contents, interrupt edges and (where the spec says they should) the same times?

**Method.** `experiments/exp1_agreement.py` generates a seeded random set with the generator's
`mixed` profile (every 4th vector contended, every 8th a leftover-burst restart, the rest
single-channel), compiles the 29 directed vectors, measures functional coverage
(`python -m vectors.coverage`) and runs `python -m harness.crosscheck` on all models. Exact
compare: every register read, every memory hash, per-channel irq edge sequences; times exact
between spec-py/qemu/sc-lt/sc-at, 10 ns (one bus cycle) for any pair with rtl
(vectors/README.md). Contended and leftover vectors are timing-free by design for the
reference-timing models; their sc-at vs rtl times are reported, not judged.

Regenerate:
- build host, 5 models: `tools/wsl 'nice -n 10 python3 -m experiments.exp1_agreement --count 2500 --seed 2027 -j 3'`
  -> `experiments/data/exp1_agreement.json` (re-run after the Q5 fix, 486.5 s of cross-check
  wall time on a loaded host); the first run with the same seed and count, before the fix, is
  kept as `experiments/data/exp1_agreement-before-x1fix.json` (277.8 s)
- Mac, 4 models: `CHIPSIM_WORK=$HOME/chipsim-work nice -n 10 python3 -m experiments.exp1_agreement --count 10000 --seed 2026 --models spec-py,sc-lt,sc-at,rtl -j 6 --tag mac`
  -> `experiments/data/exp1_agreement-mac.json`

Vectors by class:

| Run | Origin | single | contended | leftover | total |
|---|---|---|---|---|---|
| build host, 5 models (seed 2027) | directed | 26 | 2 | 1 | 29 |
| | random | 1563 | 625 | 312 | 2500 |
| Mac, 4 models (seed 2026) | directed | 26 | 2 | 1 | 29 |
| | random | 6250 | 2500 | 1250 | 10000 |

Functional coverage (`vectors.coverage`, 97 bins: error code x channel, BURST, chunk-limit
kinds, chain length, abort phase, concurrency, W1C, mask, irq edges, ...): **97/97** in both
runs.

Divergences now:

| Run | Vectors | Model runs | Clean vectors | Divergences |
|---|---|---|---|---|
| build host, first run (before Q5) | 2529 | 12643 | 2527 | 2 vectors, qemu only, memory only (below) |
| build host, re-run after Q5, same seed and count | 2529 | 12643 | **2529** | **0** |
| Mac, spec-py sc-lt sc-at rtl | 10029 | 40114 | 10029 | 0 |

(Model runs = vectors x models minus 2 runs that directed sidecars exclude on rtl.)

The two divergences of the first run, both `single`-profile random vectors:

| Vector | Op | qemu | spec-py, sc-lt, sc-at, rtl |
|---|---|---|---|
| `rand_single_s2027_01345` | 29 `MR 0x40000ff8 0x11` | `0000000c0000000076697274696f2c6d6d` (`...virtio,mm`) | 17 zero bytes |
| `rand_single_s2027_00908` | 132 `MR 0x40001020 0x198` | hash `0xca7057efa543c728` | hash `0x71471b2cb4163d7a` |

Every register value, irq edge and time in both vectors agrees on all five models. Each `MR`
covers bytes no op of the vector wrote, and QEMU's `virt` board puts its device tree at the base
of RAM (a probe vector reads the FDT magic `d00dfeed` at 0x40000000 on qemu, zeros on spec-py),
while the other models start from zeroed RAM. CONTRACT.md does not say what RAM holds at start.
Recorded as [X1](docs/bugs/experiments.md). Fixed by the QEMU owner (`docs/bugs/qemu.md` Q5:
`qemu/run_vec.py` zeroes the preloaded RAM before the first op) and CONTRACT.md now says
vector-platform RAM is zero at vector start. The re-run with the same 2529 vectors is clean on
all five models; its timing table below is identical to the first run's.

Timing agreement per model pair (all records of the class; tolerance from vectors/README.md;
the build-host rows are identical in the first run and the re-run):

| Run | Pair | Class | Timed records | Tolerance (ns) | Max abs (ns) | Mean abs (ns) |
|---|---|---|---|---|---|---|
| build host | spec-py:qemu, spec-py:sc-lt, qemu:sc-lt | single, exact | 64649 each | 0 | 0 | 0.0 |
| build host | spec-py:sc-at, qemu:sc-at, sc-lt:sc-at | single, exact | 57142 each | 0 | 0 | 0.0 |
| build host | spec-py:rtl, qemu:rtl, sc-lt:rtl, sc-at:rtl | single, rtl tolerance | 57102 each | 10 | 10 | 0.01 |
| build host | sc-at:rtl | contended, report only | 54872 | (10) | 0 | 0.0 |
| build host | sc-at:rtl | leftover, report only | 7507 | (10) | 10 | 0.0 |
| Mac | spec-py:sc-lt | single, exact | 257825 | 0 | 0 | 0.0 |
| Mac | spec-py:sc-at, sc-lt:sc-at | single, exact | 228246 each | 0 | 0 | 0.0 |
| Mac | spec-py:rtl, sc-lt:rtl, sc-at:rtl | single, rtl tolerance | 228206 each | 10 | 10 | 0.01 |
| Mac | sc-at:rtl | contended, report only | 215550 | (10) | 0 | 0.0 |
| Mac | sc-at:rtl | leftover, report only | 29579 | (10) | 10 | 0.0 |

(sc-at has fewer single-class records than sc-lt because leftover vectors are timing-free for
the contention-modelling models.) Under contention sc-at and rtl now agree to the nanosecond on
every timed record of 3125 contended vectors (2500 + 625); before the sc-at arbitration fix of
today (S5 below) the same report showed up to 320 / 490 ns on seeds 7 / 11.

### What the cross-check found while the project was built

Compiled only from the entries in `docs/bugs/*.md` whose "caught by" is the multi-model
cross-check (its divergences or its report-only timing statistics). Where one root cause is
logged in two files it is one row. Listed in `HISTORY` in `experiments/exp1_agreement.py` and
copied into the JSON.

| Class | Count | Entries |
|---|---|---|
| Runner bug | 5 | experiments.md X1 = qemu.md Q5 (QEMU runner left the `virt` device tree in RAM: 2 of 2500 vectors qemu-only memory mismatches; also closed a contract gap, CONTRACT.md now says RAM is zero), rtl.md bug 7 (RTL runner charged idle register cycles: 25 of 29 directed vectors diverged), bug 8 (`P` values in hex rejected), bug 9 = systemc.md A6 (leftover-burst drain hidden from vector time), bug 10 (reported clock went backwards after a drain) |
| Model bug | 2 | systemc.md S4 (sc-at kept a burst granted at the abort instant as a leftover, up to 170 ns late); systemc.md S5 = vectors.md observation 1 = systemc.md A2 (sc-at: a START at instant T lost arbitration to a request granted earlier in T; contended report max 320 / 490 ns; the spec's 5.2 round-robin rule was pinned at the same time, REGISTERS.md changelog) |
| Spec ambiguity | 1 | systemc.md A1 = rtl.md ambiguity 5 (bus occupancy of an aborted burst; `s2_2_start_gating` 6830 vs 6730 ns; resolved as spec 5.2 "Leftover bursts") |
| Vector / generator bug | 4 | vectors.md bug 8 (directed vectors restarted inside a leftover window unclassified), bug 10 = rtl.md ambiguity 11 (one-write rule ignored the drain: 5 of 2000 seed-7 vectors rtl-only 20-60 ns late), bug 11 (contended vectors started channels with several writes at one instant: report up to 540 ns), bug 12 (undefined bytes not propagated through later copies: 2 + 3 leftover vectors, seeds 7 and 11) |
| **Total** | **12** | |

X1 was found by this experiment's first run. Not counted: the six
planted QEMU mutations (experiment 4: caught by qtest today, by the cross-check in the earlier
run when qtest failed on the good build), and findings caught by other layers (review, pytest, `vectors.compile --check`, qtest, CTest, lint, bare metal).

**Caveats.** The seeds were chosen once, not searched. The build-host run is limited to 2500
random vectors by the ~20 min budget (QEMU's runner costs about 0.2 s of host time per vector,
`wall_time` in the JSON). Coverage bins are the generator's own model of the spec; 100% means
every bin was hit at least once, not that the spec is fully exercised.

## 2. Speed versus accuracy

**Question.** How much simulation speed does each level of timing detail cost, and what
accuracy does it buy against the cycle-accurate rtl?

**Method.** Three workloads, each generated once with `chipsim_sc_vec --bench SPEC --emit-vec`
and replayed unchanged on every model (lat_rd = lat_wr = 2): `small` = 1 channel, 256
descriptors of 64 B; `large` = 1 channel, 14 descriptors of 1 MiB; `contended` = 4 channels
started together, 64 descriptors of 16 KiB each. sc-lt runs at quanta 10 ns (its default, one
bus cycle) to 1 ms, with and without DMI. Speed = the runner's own `wall_s`, 11 repeats per
point, median with min..max; it includes the vector's memory setup and readback ops (14 MiB
`MF` fill and `MR` hash for `large`), which every runner executes in its timed loop. qemu's
`wall_s` also includes QEMU start-up; an empty vector measures that (median 0.045 s) and the
table gives qemu with it subtracted. Accuracy = each channel's completion time (rising edge of
its irq line) minus rtl's. A `poll` workload (1 channel, 4 x 64 KiB, `CH_BYTES_DONE` and
`CH_DESC_COUNT` read every 5 us while busy) shows what the LT quantum degrades.

Regenerate: `tools/wsl 'nice -n 10 python3 -m experiments.exp2_speed_accuracy --repeats 11'`
then `tools/wsl --pull results/experiments/exp2_speed_accuracy.json` ->
`experiments/data/exp2_speed_accuracy.json`. Chart: `python3 -m experiments.plot exp2 experiments/data/exp2_speed_accuracy.json`.

Build host (AMD Ryzen 3 4300U, 4 cores, Ubuntu 24.04 / WSL2, shared with other agents' jobs;
load average 1.17 / 1.55 / 2.20 at the end of the run). Wall seconds, median [min..max] of 11.
Selected sc-lt rows; every quantum is in the JSON and the chart.

| Model | `small` wall (s) | `large` wall (s) | `large` sim-ns per wall-s | `contended` wall (s) | `contended` descriptors per wall-s | Completion error vs rtl, uncontended | Completion error vs rtl, contended (mean / max per channel) |
|---|---|---|---|---|---|---|---|
| spec-py | 0.0192 [0.0175..0.0212] | 10.30 [9.95..12.59] | 4,010,401 | 2.746 [2.705..2.951] | 93.2 | 0 | 885733 / 885760 cycles (-75.0%) |
| qemu, raw | 0.305 [0.258..0.322] | 7.891 [7.837..8.129] | 5,232,393 | 2.372 [2.326..2.431] | 107.9 | 0 | 885733 / 885760 cycles (-75.0%) |
| qemu, minus 0.045 s start-up | 0.260 | 7.846 | 5,262,402 | 2.327 | 110.0 | | |
| sc-lt q=10 ns, DMI | 0.000406 [0.000403..0.001184] | 0.1610 [0.1588..0.1616] | 256,514,373 | 0.0397 [0.0386..0.0423] | 6,441.5 | 0 | 885733 / 885760 cycles (-75.0%) |
| sc-lt q=10 ns, no DMI | 0.000462 [0.000433..0.000569] | 0.1704 [0.1677..0.1740] | 242,318,021 | 0.0426 [0.0416..0.0478] | 6,004.9 | 0 | same |
| sc-lt q=1 us, DMI | 0.000280 [0.000267..0.000378] | 0.1338 [0.1327..0.1368] | 308,597,556 | 0.0340 [0.0335..0.0347] | 7,532.1 | 0 | same |
| sc-lt q=1 ms, DMI | 0.000282 [0.000255..0.000334] | 0.1271 [0.1250..0.1361] | 324,845,283 | 0.0325 [0.0316..0.0375] | 7,879.3 | 0 | same |
| sc-lt q=1 ms, no DMI | 0.000314 [0.000298..0.000421] | 0.1373 [0.1364..0.1468] | 300,827,025 | 0.0354 [0.0349..0.0363] | 7,242.7 | 0 | same |
| sc-at | 0.000767 [0.000703..0.000947] | 0.2352 [0.2308..0.2393] | 175,558,858 | 0.0645 [0.0636..0.0659] | 3,968.7 | 0 | 0 / 0 cycles |
| rtl (reference) | 0.00516 [0.00474..0.00917] | 2.453 [2.432..2.518] | 16,834,298 | 0.702 [0.692..0.708] | 364.5 | - | - |

Simulated time per workload: `small` 71,690 ns, `large` 41,288,810 ns on every model;
`contended` 11,811,850 ns on sc-at and rtl, 2,954,250 ns on the reference-timing models. So
sim-ns per wall-second is not comparable across models under contention; descriptors per
wall-second (same work for every model) is.

![Speed vs timing error](docs/img/exp2_speed_vs_error.png)

What the LT quantum trades away (`poll` workload, 148 reads of `CH_BYTES_DONE` = 147 polls +
the final read; completion at 737,600 ns on every model):

| Model | `CH_BYTES_DONE` reads differing from rtl | Max ahead (bytes) | Mean abs diff (bytes) | `CH_DESC_COUNT` reads differing | Completion vs rtl (ns) |
|---|---|---|---|---|---|
| spec-py, qemu, sc-at, sc-lt q=10 ns, q=100 ns | 0 / 148 | 0 | 0 | 0 | 0 |
| sc-lt q=1 us | 16 / 148 | 256 | 27.7 | 0 | 0 |
| sc-lt q=10 us | 82 / 148 | 3456 | 1063.8 | 1 | 0 |
| sc-lt q=100 us | 140 / 148 | 33792 | 16259.5 | 39 | 0 |
| sc-lt q=1 ms | 147 / 148 | 260480 | 129833.5 | 110 | 0 |

(DMI on or off gives identical values.) This is what systemc/README.md predicts: progress
registers read while `BUSY` run ahead by up to one quantum of work (at 1 ms, 260,480 of the
262,144 bytes were already reported done), while interrupt edges, completion time, final status
and memory stay exact because LT synchronises before every `IRQ_STATUS` change. In exchange
the quantum buys little on this platform: 1 ms instead of 10 ns makes `large` 1.27x faster
(0.161 -> 0.127 s) and `contended` 1.22x. Turning DMI off costs 7-10% on `contended` and 9-16% on `small` at every quantum, 6-12% on `large` except at 10 us and 100 us, where host noise (spreads of 83-114%) swamps it. We did not profile
where the rest of LT's time goes.

Reading the table: on uncontended work every model gets every completion time exactly right
(0 cycles), so speed is free accuracy-wise: sc-lt does `large` 15x faster than rtl (2.453 /
0.161 s) and sc-at 10x. Under contention the reference-timing models (spec-py, qemu, sc-lt) are
blind to the shared bus and report every channel done after 25% of the real time (error
-75.0%, 885,760 cycles); sc-at tracks rtl to the cycle at 10.9x rtl's speed (0.702 / 0.0645 s).
spec-py and qemu are the slowest rows. Both runners are Python, and the timed loop includes the
vector's 14 MiB fill and hash (for qemu through the qtest socket); we did not profile how the
time splits. It says nothing about QEMU running software, where the device model costs two timer
callbacks per descriptor (qemu/README.md).

**Caveats.** One host, shared: other agents' jobs may have run at the same time (load average
1.17 / 1.55 / 2.20 when it ended); sub-millisecond `small` timings have spreads up to 192%, so only their medians
mean anything. Some sc-lt medians do not rise monotonically with the quantum (10 us is slower
than 1 us on `large`, spread 106%): host noise, not a model effect. The bench STARTs the 4
channels with consecutive writes at t = 0, which costs rtl one cycle per extra write; sc-at and
rtl still agree exactly ([X2](docs/bugs/experiments.md)).

## 3. Architecture question: does a second channel buy bandwidth?

**Question.** With all four channels sharing one bus master port (spec 5.2: one burst at a
time, a burst holds the bus from request to last beat), how does aggregate copy throughput
scale with the number of active channels, and how do burst length and bus latency move the
point where it flattens?

**Method.** sc-at sweep (`experiments/exp3_architecture.py`): active channels 1-4 x BURST field
0-4 (1, 2, 4, 8, 16 beats) x LAT_RD = LAT_WR in {1, 2, 4, 8, 16} cycles, for two fixed total
payloads split evenly over the active channels: 48 descriptors of 4 KiB (192 KiB) and 192
descriptors of 256 B (48 KiB); 200 points. Throughput = total bytes / completion time of the
last channel (simulated time). Bus occupancy = the spec 5.1 cost of every burst (fetches and
chunk reads/writes, which never overlap) divided by that completion time; derived, the model
does not export a counter. Every point's vector (`--emit-vec`) was replayed on rtl and every
channel's completion time compared (more than the 12 points required: all 200).

Regenerate (Mac; simulated time, so the host does not matter):
`CHIPSIM_WORK=$HOME/chipsim-work python3 -m experiments.exp3_architecture -j 6` ->
`experiments/data/exp3_architecture.json`; charts: `python3 -m experiments.plot exp3 experiments/data/exp3_architecture.json`.

Throughput, MB/s of simulated time, 4 channels (1 channel in brackets), 4 KiB descriptors:

| Max burst \ LAT_RD = LAT_WR | 1 | 2 | 4 | 8 | 16 |
|---|---|---|---|---|---|
| 1 beat | 199.5 (199.3) | 133.1 (133.0) | 79.9 (79.8) | 44.4 (44.4) | 23.5 (23.5) |
| 2 beats | 265.8 (265.5) | 199.4 (199.2) | 133.0 (132.9) | 79.8 (79.8) | 44.3 (44.3) |
| 4 beats | 318.8 (318.3) | 265.6 (265.3) | 199.2 (199.0) | 132.8 (132.7) | 79.7 (79.7) |
| 8 beats | 354.0 (353.4) | 318.5 (318.0) | 265.3 (264.9) | 198.8 (198.6) | 132.5 (132.4) |
| 16 beats | 374.7 (374.1) | 353.7 (353.1) | 318.0 (317.5) | 264.6 (264.3) | 198.1 (197.9) |

256 B descriptors:

| Max burst \ LAT_RD = LAT_WR | 1 | 2 | 4 | 8 | 16 |
|---|---|---|---|---|---|
| 1 beat | 192.5 (189.6) | 129.3 (128.0) | 78.0 (77.6) | 43.5 (43.4) | 23.1 (23.1) |
| 2 beats | 253.5 (248.5) | 191.0 (188.2) | 128.0 (126.7) | 77.1 (76.6) | 43.0 (42.8) |
| 4 beats | 301.2 (294.3) | 251.0 (246.2) | 188.2 (185.5) | 125.5 (124.3) | 75.3 (74.9) |
| 8 beats | 332.5 (324.1) | 297.7 (290.9) | 246.2 (241.5) | 182.9 (180.3) | 120.8 (119.6) |
| 16 beats | 350.7 (341.3) | 328.2 (320.0) | 290.9 (284.4) | 237.0 (232.7) | 173.0 (170.7) |

| | 4 KiB descriptors | 256 B descriptors |
|---|---|---|
| Throughput gain 1 -> 4 channels, over the 25 burst x latency points | 0.01% .. 0.18% | 0.18% .. 2.74% |
| Gain 2 -> 4 channels | 0.000% | 0.000% |
| Bus occupancy with 1 channel | 0.9982 .. 0.9999 | 0.9733 .. 0.9982 |
| Bus occupancy with 2-4 channels | 1.0 | 1.0 |
| Per-channel completion, 16 beats, LAT 2, 4 channels (ns) | 555300, 555480, 555660, 555840 | 149220, 149400, 149580, 149760 |
| Same, 1 channel carrying the whole payload (ns) | 556800 | 153600 |

![Throughput vs channels, 4 KiB](docs/img/exp3_throughput_4k.png)
![Throughput vs channels, 256 B](docs/img/exp3_throughput_256b.png)
![Throughput heatmap](docs/img/exp3_heatmap.png)

Contention flattens aggregate throughput at **one** channel for 4 KiB descriptors (a second
adds at most 0.18%) and at **two** for 256 B descriptors (a third and fourth add 0.000%): a single channel keeps the bus busy for everything except its 2-cycle
descriptor decode, and a second channel fills exactly those gaps (2.74% at most, with short
descriptors, 16-beat bursts and LAT 1, where decode is the largest fraction). Neither burst
length nor latency moves that point; they move the ceiling. Throughput follows the spec 5.1
burst cost, 8b bytes per (LAT_RD + LAT_WR + 2b) cycles for b-beat chunks: 16-beat bursts give
1.88x (LAT 1) to 8.43x (LAT 16) the throughput of 1-beat bursts, and the copy can never exceed
400 MB/s (8 bytes per 10 ns cycle, every byte crossing the bus twice). Round-robin shares the
bus fairly: at 16 beats and LAT 2 the 4 channels finish within 540 ns of each other (0.1% of
the run for 4 KiB, 0.4% for 256 B); over all 4-channel points the largest gap is 960 ns.

**Validation.** sc-at vs rtl on all 200 points: 500 of 500 channel completion times identical
(max error 0 ns, 0%).

**Design recommendation.** With a single shared, one-burst-at-a-time master port, extra
channels add concurrency and isolation but not bandwidth: one channel already uses 97-99.99%
of the bus. To raise copy throughput, spend the effort on the bus side instead: default to
16-beat bursts and hide latency (for example by allowing a read and a write burst, or several
bursts, in flight at once), since latency, not channel count, is what caps throughput here.

**Caveats.** The result is a property of the spec's bus model (5.1, 5.2), which sc-at and rtl
both implement: no outstanding transactions, memory with fixed latency and no back-pressure.
Throughput is in simulated time at the spec's 100 MHz bus clock. "Bus occupancy" is computed
from the spec's burst costs, not read from a model counter.

## 4. Bring-up ladder reliability and time to diagnosis

**Question.** Does the bring-up ladder (harness/README.md: spec -> smoke -> qtest -> models ->
crosscheck -> baremetal -> boot -> linux, each stage gating the next) pass reliably on a good
build, and when a model bug or device fault is planted, which stage catches it, how fast, and
what does the triage point at?

**Method.** `experiments/exp4_ladder.py` runs `python -m harness ladder` 20 times back to back
(defaults: directed vectors only in the crosscheck stage), aggregates with
`python -m harness report <the 20 run dirs> --aggregate`, then runs `python -m harness inject --all`:
six single-line QEMU mutations (`harness/mutations/`) climbed with the mutant binary, and
QEMU fault-injection scenarios. Detection time = ladder wall time up to and including the
catching stage (harness/README.md).

Two series of 20 ladders, both on the build host:
- **first run** (before the abort-test fix, driver.md D7), with inject:
  `tools/wsl 'nice -n 10 python3 -m experiments.exp4_ladder --runs 20'` ->
  `experiments/data/exp4_ladder-before-d7.json` (ladder dirs `results/ladder/20261204T202735Z`
  .. `20261204T203608Z`, inject `results/inject/20261204T203633Z`);
- **re-run** after D7 (driver modules rebuilt, abort-test `.ko` dated 13:28), ladders only:
  `tools/wsl 'nice -n 10 python3 -m experiments.exp4_ladder --runs 20 --no-inject'` ->
  `experiments/data/exp4_ladder.json`.

Chart (re-run): `python3 -m experiments.plot exp4 experiments/data/exp4_ladder.json`.

**First run** (before D7). Build host (AMD Ryzen 3 4300U, 4 cores, WSL2, shared; 1-minute
load average 1.3-2.0 at the start of each ladder), wall seconds per stage over 20 runs:

| Stage | Runs | Passed | Pass rate | Mean (s) | Min (s) | Max (s) | Counts in each passing run |
|---|---|---|---|---|---|---|---|
| spec | 20 | 20 | 100% | 0.78 | 0.74 | 0.87 | |
| smoke | 20 | 20 | 100% | 0.32 | 0.31 | 0.38 | |
| qtest | 20 | 20 | 100% | 3.53 | 3.49 | 3.77 | 18/18 tests |
| models | 20 | 20 | 100% | 0.95 | 0.75 | 2.08 | |
| crosscheck | 20 | 20 | 100% | 3.05 | 2.83 | 4.77 | 29 directed vectors x 5 models, 0 divergences |
| baremetal | 20 | 20 | 100% | 1.73 | 1.67 | 1.80 | 32/32 |
| boot | 20 | 20 | 100% | 2.63 | 2.47 | 2.96 | |
| linux | 20 | **19** | **95%** | 13.39 | 12.36 | 15.10 | dmatest 3165 tests, 0 failures |

**19 of 20** ladders passed end to end; a whole ladder took 26.4 s on average (24.8 .. 29.2 s).
The one failure (run 10, `results/ladder/20261204T203141Z`) is in stage 4: the driver's abort
test found channel 0's 4 MiB copy already complete at its first poll (`FAIL not caught
mid-flight: status 1 residue 0 after 0 us`); channels 1-3 and dmatest passed. Most likely a
host-scheduling race, since stage 4 runs QEMU without `-icount`; recorded as
[X3](docs/bugs/experiments.md). Fixed by the driver owner as driver.md D7: a copy that finished
before `terminate` is now inconclusive and retried with an 8 MiB, then 12 MiB copy.

**Re-run after D7** (same host; 1-minute load average 1.0-4.2 at the start of each ladder,
4.2 and 3.1 for the first two), 20 runs, `harness report --aggregate`:

| Stage | Runs | Passed | Pass rate | Mean (s) | Min (s) | Max (s) |
|---|---|---|---|---|---|---|
| spec | 20 | 20 | 100% | 0.8 | 0.7 | 1.3 |
| smoke | 20 | 20 | 100% | 0.3 | 0.3 | 0.5 |
| qtest | 20 | 20 | 100% | 3.6 | 3.5 | 3.9 |
| models | 20 | 20 | 100% | 0.8 | 0.8 | 2.3 |
| crosscheck | 20 | 20 | 100% | 3.0 | 2.8 | 4.6 |
| baremetal | 20 | **19** | 95% | 1.8 | 1.7 | 2.0 |
| boot | 20 | 19 | 95% | 2.6 | 2.4 | 2.9 |
| linux | 20 | 19 | 95% | 14.7 | 12.8 | 15.9 |

Again **19 of 20** end to end (passing ladders 27.7 s on average, 25.6 .. 31.1 s), but the
failure moved. Stage 4 passed in all 19 runs that reached it, and its abort test caught every
copy mid-flight on the first attempt (76 channel runs: `attempts=1 inconclusive=0`), so the D7
retry was never needed. The one failure (run 5, `results/ladder/20261204T213908Z`) is a harness
false failure in `baremetal`: the guest printed `CHIPSIM-BAREMETAL: PASS (32 tests)` and the
stage counted 32/32, but reported `boot banners missing: verdict`, most likely a race between
the verdict match and the banner timeline in `harness/stages.py`; `boot` and `linux` were then
not run (counted as not passed in the table). Recorded as [X4](docs/bugs/experiments.md).
That series is kept as `experiments/data/exp4_ladder-after-d7-before-x4fix.json`.

**Third series, after the X4 fix** (same host, same command, the harness now reads the boot
timeline after the console reader has drained), `experiments/data/exp4_ladder.json`:

| Stage | Runs | Passed | Pass rate | Mean (s) | Min (s) | Max (s) |
|---|---|---|---|---|---|---|
| spec | 20 | 20 | 100% | 0.8 | 0.7 | 1.7 |
| smoke | 20 | 20 | 100% | 0.3 | 0.3 | 0.6 |
| qtest | 20 | 20 | 100% | 3.6 | 3.5 | 4.0 |
| models | 20 | 20 | 100% | 0.8 | 0.7 | 1.7 |
| crosscheck | 20 | 20 | 100% | 3.1 | 2.8 | 4.7 |
| baremetal | 20 | 20 | 100% | 1.8 | 1.7 | 2.2 |
| boot | 20 | 20 | 100% | 2.6 | 2.4 | 2.9 |
| linux | 20 | 20 | 100% | 14.5 | 12.9 | 15.7 |

**20 of 20** end to end. Across the three series that is 58 of 60 ladders, and both failures
were tooling bugs (a test race and a harness race), not model, firmware or driver bugs. Twenty
runs cannot show that no rarer flake remains.

![Ladder stage times](docs/img/exp4_ladder_stages.png)

Planted bugs and faults (first run, `harness inject --all`, 336 s for all 12 scenarios; not
repeated after D7, which changes only the abort test):

| Scenario | Injected | First stage that caught it | Detection (s) | What the stage reported |
|---|---|---|---|---|
| baseline | good build | (all pass) | - | |
| mut-01-bytes-done-abort | `BYTES_DONE` counts one chunk too many on ABORT | qtest | 2.7 | qtest aborted after 8 ok |
| mut-02-w1c-clears-all | a W1C to `IRQ_STATUS` clears every bit | qtest | 2.8 | qtest aborted after 9 ok |
| mut-03-dst-err-code | destination bus error reports `SRC_BUSERR` (2) instead of `DST_BUSERR` (3) | qtest | 2.5 | qtest aborted after 7 ok |
| mut-04-irq-ignores-mask | irq lines ignore `IRQ_MASK` | qtest | 1.9 | qtest aborted after 4 ok (`expect_end_at: 'irq(...`) |
| mut-05-no-4k-split-src | no 4 KiB split on the source side (data right, timing wrong) | qtest | 2.1 | qtest aborted after 5 ok (`test_4k_boundary`) |
| mut-06-chain-len-off-by-one | `CHAIN_LEN` after 257 descriptors instead of 256 | qtest | 2.4 | qtest aborted after 7 ok |
| fault-src | 10% of source reads fail, standard firmware | baremetal | 80.0 | `FAIL (21/32)`; first: `polled_copy/ch0: CH_STATUS = 0x00000204` (ERR_CODE 2) |
| fault-dst | 10% of destination writes fail, standard firmware | baremetal | 78.9 | `FAIL (21/32)`; first: `CH_STATUS = 0x00000304` (ERR_CODE 3) |
| fault-desc | 10% of descriptor fetches fail, standard firmware | baremetal | 64.5 | `FAIL (11/32)`; first: `polled_copy/ch2: CH_STATUS = 0x00000104` (ERR_CODE 1) |
| fault-recovery | 5% source faults, fault-recovery firmware (control) | none: passed, as intended | - | |
| fault-linux | 2% source faults under Linux dmatest | none: boot and linux passed | - | in fault mode the linux stage passes when every dmatest failure is a driver-counted error, so a pass is the expected result |

Every mutation was caught 1.9-2.8 s into the ladder, by the first stage that exercises device
behaviour (qtest), with the failing qtest named. The qtest stage passes on the good build now;
in the earlier inject run quoted in harness/README.md (qtest then failing on the baseline,
bug H7) the same six were caught by the cross-check at 4.9-7.5 s. Device faults are, correctly,
invisible to the register-level stages and caught by the first stage that runs firmware on the
device; most of their detection time is the bare-metal suite running to its verdict (the
`baremetal` stage itself takes 1.7 s on a good build).

What the triage bundle pointed at, excerpt of
`results/inject/20261204T203633Z/fault-src/baremetal/triage.md` (copied into
`experiments/data/exp4_ladder-before-d7.json`, `inject.triage_excerpts`):

```
**Diagnosis:** stopped after the failure at EL3 in console_pl011_core_putc()+0x24 [bl31.elf] (cpu0); last boot stage seen: bare-metal verdict

- Reason: CHIPSIM-BAREMETAL: FAIL (21/32); first failure polled_copy/ch0: ch0 CH_STATUS = 0x00000204, expected 0x00000002 (ERR_CODE 2)
- Detected after 79.6 s of guest run time
...
IRQ_STATUS = 0x00010000: DONE=0b0000 DESC=0b0000 ERR=0b0001
CH0.CH_CTRL = 0x00000401: ENABLE=1 START=0 ABORT=0 DESC_IRQ_ALL=0 BURST=4
CH0.CH_STATUS = 0x00000204: BUSY=0 DONE=0 ERROR=1 ERR_CODE=2 (SRC_BUSERR)
```

The decoded registers name the failing channel and the error class (`SRC_BUSERR`) directly; the
CPU lines show the firmware had already reached its verdict (CPU 0 printing in BL31, CPU 1
parked), so the fault is in the device's answers, not in a hang.

**Caveats.** 20 runs bound a failure rate only loosely (1 failure in 20, twice, each from a
different cause). The re-run started while the host was still loaded (load average 4.2). The six mutations are
all in the QEMU model; SystemC and RTL mutations are covered by their own suites
(`rtl/tests/mutants.sh`), not by `inject`. A stage caught by qtest has no triage bundle (the
qtest failure line is the diagnosis). Ladder times were measured under `nice -n 10` on a shared
host.

## 5. Software on the platform

**Question.** Does unmodified kernel infrastructure (the kernel's own `dmatest`, the dmaengine
core, virt-dma) run cleanly on the platform through our driver, including under the debug
kernel's checkers and with device faults injected, and how long does the boot chain take?

**Method.** `experiments/exp5_software.py` runs `scripts/run_dmatest.sh` ten times one after
the other: the normal kernel at 500, 500, 1000 and 200 iterations, the debug kernel
(`Image.debug`: KASAN, `DMA_API_DEBUG`, lockdep, driver/README.md) at 200 and 100, and four
fault-injection runs (`--fault desc:5`, `src:1`, `dst:1` on normal, `desc:5` on debug). Each run
boots TF-A -> U-Boot -> Linux on QEMU 11.1.4 with the `chipsim-dma` model, runs the four dmatest
passes (concurrent, queued, polled, large; buffer sizes fixed by the script: 16 KiB, 256 KiB for
`large`), then, except in fault mode, the mid-copy abort test (one 4 MiB copy per channel
terminated while running). A run passes only if every dmatest thread passes (fault mode: every
failure is one driver-counted error), the driver's counters match, and dmesg holds no `BUG:`,
`KASAN`, `DMA-API` or `WARNING:` line. Then 5 boots to the shell with `boot/tools/stamp_log.py`
(the docs/BOOT.md recipe) and `boot/tools/boot_timeline.py`.

Regenerate: `tools/wsl 'nice -n 10 python3 -m experiments.exp5_software --boots 5'` ->
`experiments/data/exp5_software.json` (run directories under
`results/experiments/exp5-20261204T130348/`). Chart: `python3 -m experiments.plot exp5 experiments/data/exp5_software.json`.

dmatest (kernel 6.18.66-chipsim / 6.18.66-chipsim-debug, build host):

| Kernel | Iterations | Fault | dmatest tests | Failures | Bytes copied | Driver transfers / errors | Abort test (4 channels) | Splat lines | Result |
|---|---|---|---|---|---|---|---|---|---|
| normal | 500 | - | 3165 | 0 | 36,178,944 | 3165 / 0 | 4/4 PASS, aborted at 98304, 72192, 70272, 70016 B | 0 | PASS |
| normal | 500 | - | 3165 | 0 | 36,006,584 | 3165 / 0 | 4/4 PASS, at 228480, 164096, 80000, 364160 B | 0 | PASS |
| normal | 1000 | - | 6330 | 0 | 72,230,312 | 6330 / 0 | 4/4 PASS, at 95104, 71168, 70528, 60288 B | 0 | PASS |
| normal | 200 | - | 1266 | 0 | 14,728,520 | 1266 / 0 | 4/4 PASS, at 157568, 73984, 74496, 64384 B | 0 | PASS |
| debug | 200 | - | 1266 | 0 | 14,647,392 | 1266 / 0 | 4/4 PASS, at 307456, 89856, 115200, 163968 B | 0 | PASS |
| debug | 100 | - | 633 | 0 | 7,389,064 | 633 / 0 | 4/4 PASS, at 291840, 94592, 92288, 96896 B | 0 | PASS |
| normal | 200 | desc 5% | 866 | 50 | 10,426,920 | 816 / 50 (ERR_CODE 1) | not run in fault mode | 0 | PASS |
| normal | 200 | src 1% | 866 | 392 | 3,027,048 | 474 / 392 (ERR_CODE 2) | not run in fault mode | 0 | PASS |
| normal | 200 | dst 1% | 866 | 391 | 2,989,592 | 475 / 391 (ERR_CODE 3) | not run in fault mode | 0 | PASS |
| debug | 100 | desc 5% | 433 | 21 | 5,169,888 | 412 / 21 (ERR_CODE 1) | not run in fault mode | 0 | PASS |

Totals: without faults 15,825 dmatest tests (13,926 normal + 1,899 debug), **0 failures**,
181,180,816 bytes, 24/24 mid-copy aborts correct (data before the abort point equal to the
source, nothing written past the in-flight chunk, `IRQ_STATUS` 0 afterwards), no KASAN,
DMA-API debug or lockdep report. With faults: 3031 tests, 854 failures, each matched by exactly
one driver-counted error of the injected kind, and transfers kept succeeding after errors.
Hardware `PERF_BYTES` equals the driver's byte count in every run except `src` and `dst`
faults, where it is larger by 1,663,632 and 1,718,272 bytes: `PERF_BYTES` also counts the chunks
a failed transfer copied before its error (spec 4.1, 7), which the test allows
(`driver/test/dmatest_console.py`, line 323).

Boot timeline, 5 boots to the shell, then poweroff. Clock: **host monotonic time** in ms since
`stamp_log.py` started `scripts/run_boot.sh`, taken when each console line arrived; not guest
time. Build host, shared with other agents (load average not recorded per boot).

| Stage | EL | Starts at (ms, median) | Duration (ms, median) | Min | Max |
|---|---|---|---|---|---|
| QEMU start -> first BL1 output | - | 0.0 | 102.8 | 101.2 | 117.4 |
| TF-A BL1 (boot ROM) | EL3 | 102.8 | 6.0 | 5.8 | 6.2 |
| TF-A BL2 (trusted boot firmware) | S-EL1 | 108.9 | 21.7 | 21.5 | 22.1 |
| TF-A BL31 (EL3 runtime) init | EL3 | 130.9 | 15.3 | 15.1 | 16.4 |
| U-Boot proper (BL33) to bootcmd | EL2 | 146.0 | 283.8 | 248.5 | 296.0 |
| U-Boot script + booti (load, FDT fixup) | EL2 | 428.8 | 82.8 | 79.9 | 85.6 |
| Linux kernel init | EL2 entry, runs EL1 | 512.8 | 1033.2 | 1007.2 | 1081.4 |
| Userspace: BusyBox init + rcS | EL0 | 1546.0 | 1186.0 | 1166.6 | 1226.1 |
| Shell prompt reached | EL0 | **2732.0** | - | 2662.3 | 2820.7 |

![Boot timeline](docs/img/exp5_boot_timeline.png)

**Caveats.** All on QEMU, which does not model caches: nothing here says anything about cache
coherency beyond the driver using the DMA API correctly, and dmatest's iops are host-dependent
numbers that say nothing about hardware (not reported). Buffer sizes are fixed by
`run_dmatest.sh`; only the iteration count was varied. BL1's lines arrive in one pipe read, so
its 6 ms is below the tool's resolution (docs/BOOT.md). Section 5 was measured **before**
driver.md D7, with the old abort test (one 4 MiB copy per channel, no retry); that test failed
once in the first 20-ladder run of experiment 4 ([X3](docs/bugs/experiments.md)) and passed
24/24 here. D7 made it retry an inconclusive attempt with an 8 MiB, then 12 MiB copy; it was not
re-run for this section. The build host's WSL VM restarted shortly before this run (a first launch never started
and was discarded); no number above comes from before the restart.
