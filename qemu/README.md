# QEMU functional model: `chipsim-dma`

The fast functional model of the ChipSim DMA engine (`docs/REGISTERS.md`, spec 1.0), as a
QEMU sysbus device wired into the `virt` machine, plus its qtest suite and the vector runner
used by the cross-check.

| Path | What |
|---|---|
| `hw/dma/chipsim_dma.c`, `include/hw/dma/chipsim_dma.h` | The device model (new files, copied into the QEMU tree) |
| `tests/qtest/chipsim-dma-test.c` | Register-level qtest suite (new file, copied into the QEMU tree) |
| `patches/000*.patch` | Edits to existing QEMU files: build glue and trace events, `virt` wiring, qtest registration |
| `run_qtest.sh` | Runs the qtest suite |
| `run_vec.py` | Vector runner (`docs/CONTRACT.md`), stdlib-only Python |
| `tests/*.vec` | Small hand-written vectors for the runner |

The register header `include/chipsim_dma_regs.h` (generated from the spec) is copied into
the QEMU tree as `include/hw/dma/chipsim_dma_regs.h`, so the model and the qtest use the
same offsets and field definitions as every other component.

## Build and test

QEMU is pinned in `scripts/versions.env` (`QEMU_TAG`). On the Ubuntu 24.04 build host:

```
scripts/build_qemu.sh                  # clone, patch, configure, build, install (idempotent)
qemu/run_qtest.sh                      # the qtest suite (add --tap or -p /aarch64/chipsim-dma/<name>)
qemu/run_vec.py --vec qemu/tests/single.vec --out build/single.jsonl
```

From the Mac, wrap each command in `tools/wsl '...'`. The build installs
`$CHIPSIM_WORK/out/qemu/bin/qemu-system-aarch64` and `$CHIPSIM_WORK/out/qemu/tests/chipsim-dma-test`.
Re-running the build after editing only the device or test source is an incremental ninja
build; editing a patch resets the QEMU tree to the tag and re-applies the series.

The patches are `git format-patch` output against the pinned tag. To change one, commit the
edit on top of the tag in a QEMU checkout and regenerate the series with
`git format-patch --no-signature --zero-commit -N -o qemu/patches <tag>`.

## On the `virt` machine

| Item | Value |
|---|---|
| Registers | `0x0B00_0000`, 4 KiB (free hole between virtio-mmio and the platform bus) |
| Interrupts | SPI 12..15, channel `n` on SPI `12 + n`, level-high (unused in `virt`'s irqmap) |
| FDT node | `/dma@b000000`: `compatible = "chipsim,dma-1.0"`, `reg`, 4 `interrupts`, `#dma-cells = <1>` |
| QOM path | `/machine/chipsim-dma0` (the machine property already owns the name `chipsim-dma`) |
| Machine property | `-machine virt,chipsim-dma=off` removes it (default on for `virt-11.1`, off for older machine types) |

Device properties (set with `-global chipsim-dma.<prop>=<value>`):

| Property | Default | Meaning |
|---|---|---|
| `lat-rd`, `lat-wr` | 2, 2 | `LAT_RD`, `LAT_WR` of spec section 5, in bus cycles |
| `fault-kind` | `none` | Fault injection (spec 9): `none`, `desc`, `src` or `dst` |
| `fault-rate` | 0 | Percentage (0..100) of accesses of that kind that fail with a bus error |
| `fault-seed` | 1 | PRNG seed; channel `n` uses its own xorshift32 stream seeded with `seed + n` |
| `next-event-ns` | (read-only) | Virtual time of the model's next timer wake-up, -1 if none; used by test harnesses |

Trace events: `-trace 'chipsim_dma_*'` logs every register access, START, descriptor fetch,
chunk batches, descriptor completion, chain completion, errors, aborts, irq line changes and
resets.

## How the model keeps exact time cheaply

Timing follows spec 5.1 exactly, per channel and without bus contention (the QEMU row of the
table in 5.2). Nothing is simulated while time passes. Each busy channel stores the step of
the chain walk it is in (fetch, decode, chunk read, chunk write) and when that step ends.
Every register access and every timer callback first replays all steps that ended at or
before "now", each at its own timestamp, so registers read exactly what the reference timing
says. The one timer is armed for the next instant at which `IRQ_STATUS` can change, which is
predicted from the latched descriptor and the memory map (and the injected-fault schedule),
plus once per descriptor at the end of its fetch, because the next descriptor's contents are
never guessed. A single-descriptor copy of any size therefore costs two timer callbacks
(end of fetch, completion), not one per chunk.

Migration: all state is in VMState, including a chunk whose source has been read but not yet
written. Engine timestamps are rebased on load, so a transfer in flight resumes with exactly
the latency it had left (the qtest suite migrates mid-chunk to a file and checks the
remaining event times).

## The vector runner

`run_vec.py` starts QEMU with `-machine virt,gic-version=3 -m 128M -accel qtest -display
none`, talks the qtest protocol over a Unix socket (registers, memory, clock) and QMP over a
second one (only to read `next-event-ns`). It intercepts the device's four outgoing
interrupt lines, so every edge arrives as one message. Time only moves in `ADV` and `WAIT`,
and always in steps to `min(next device event, target)`: edges are stamped with their exact
time and `WAIT` stops exactly on the edge. The JSON-lines output follows `docs/CONTRACT.md`.
In `WAIT` records, `lines` is the set of high lines ANDed with the mask; `--param` overrides
a `P` line.
