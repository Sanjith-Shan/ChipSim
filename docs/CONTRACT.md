# ChipSim: internal build contract

How the pieces of this repo fit together. Every component is written against this file and
`docs/REGISTERS.md`. If something here is wrong or ambiguous, fix this file first.

## What the project is

A virtual ARM platform for pre-silicon bring-up of one hardware block, a descriptor-based DMA
engine (`docs/REGISTERS.md`). The block is modelled four ways and the models are cross-checked
from one set of test vectors:

| Model | Dir | Language | Role |
|---|---|---|---|
| QEMU device | `qemu/` | C | Fast functional model. Runs real software (firmware, Linux) |
| SystemC TLM-2.0 LT | `systemc/` | C++17 | Loosely timed, temporal decoupling |
| SystemC TLM-2.0 AT | `systemc/` | C++17 | Approximately timed, bus contention |
| RTL | `rtl/` | SystemVerilog, Verilator | Cycle-accurate implementation, timing reference |

Software on the platform: a bare-metal firmware test (`baremetal/`), the boot chain
TF-A, U-Boot, Linux (`boot/`), and a Linux `dmaengine` driver (`driver/`). A Python harness
(`harness/`) builds, boots, tests and reports everything, locally and in CI.

## Repo layout and ownership

```
spec/chipsim_dma.yaml     machine-readable register map (source of truth with docs/REGISTERS.md)
include/                  generated C header (chipsim_dma_regs.h)
tools/regmap/             codegen: YAML -> C header, SV package, markdown tables, trace decoder
tools/wsl                 dev helper: run a command on the Linux build host (see below)
qemu/                     device model source, virt wiring patch series, qtest suite, vec runner
systemc/                  LT + AT models, memory, interconnect, CTest tests, vec runner
rtl/                      SystemVerilog RTL, Verilator testbench, vec runner
vectors/                  directed vectors (YAML), vector compiler, random generator
harness/                  python -m harness: run, ladder, crosscheck, experiments, triage
baremetal/                freestanding AArch64 firmware test
boot/                     TF-A / U-Boot / Linux / Buildroot configs
driver/                   Linux dmaengine driver (out-of-tree module)
scripts/                  build scripts, one per component (build_qemu.sh, build_systemc.sh, ...)
docs/                     REGISTERS.md, CONTRACT.md, BOOT.md, BUGS.md, bugs/<area>.md, INTERVIEW.md
results/                  run output (git-ignored except curated files named in RESULTS.md)
.github/workflows/        CI
```

## Build host and paths

Everything builds and runs on **Ubuntu 24.04 x86-64** (the same image as GitHub Actions
`ubuntu-24.04`). All scripts must work unchanged on a plain Ubuntu 24.04 machine and in CI.

- `CHIPSIM_WORK` (default `$HOME/chipsim/work`): third-party sources, build trees, artifacts.
  Nothing is ever built inside the repo checkout.
- Layout under `$CHIPSIM_WORK`: `src/<name>` (third-party checkouts), `build/<name>`,
  `out/` (final artifacts: `out/qemu/bin/qemu-system-aarch64`, `out/systemc/`, `out/bl1.bin`,
  `out/Image`, `out/rootfs.cpio.gz`, ...). Each script documents what it puts in `out/`.
- Every third-party component is pinned to an exact tag or commit in `scripts/versions.env`.
- Base Ubuntu 24.04 packages (the list the build-script headers refer to):
  `build-essential git ninja-build cmake pkg-config ccache python3 python3-venv python3-dev
  python3-setuptools python3-pyelftools python3-yaml python3-pytest python3-pexpect
  libglib2.0-dev libpixman-1-dev libslirp-dev libfdt-dev zlib1g-dev flex bison bc libssl-dev
  libelf-dev libncurses-dev libgnutls28-dev uuid-dev swig gcc-aarch64-linux-gnu
  g++-aarch64-linux-gnu device-tree-compiler verilator qemu-system-arm u-boot-tools
  gdb-multiarch rsync cpio unzip wget curl file xz-utils zstd lz4 dwarves`.
- Build scripts are idempotent, skip work that is already done, and use `ccache` when present.

## Vector format

One set of vectors drives every model. Authors write YAML (`vectors/directed/*.yaml`). The
vector compiler turns each into a flat `.vec` text file that the C++ and Python runners parse
with no dependencies. The generator writes `.vec`-equivalent YAML too.

### Compiled `.vec` file

One operation per line. `#` starts a comment. Numbers are hex with `0x` prefix except `ns`
values, which are decimal. Register addresses are **offsets** into the register window.

```
P <name> <value>          model parameter, only before the first other op. Names: lat_rd, lat_wr
W <off> <val>             32-bit register write
R <off>                   32-bit register read
MW <addr> <hexbytes>      write bytes to memory (hexbytes: contiguous, lower-case, 2 chars/byte)
MF <addr> <len> <seed>    fill memory with the PRNG stream below
MR <addr> <len>           read memory, report the FNV-1a 64 hash (and the bytes if len <= 64)
ADV <ns>                  advance simulated time by ns
WAIT <mask> <timeout_ns>  advance time until any irq line in mask (bit n = channel n) is high,
                          or until timeout_ns has elapsed. If a line is already high, returns at once.
                          The result's "lines" is the set of irq lines that are high, ANDed with mask
END
```

A `--param` on the runner command line overrides a `P` line in the vector.

Time model: the vector owns simulated time. `W`, `R`, `MW`, `MF`, `MR` take zero vector time.
`ADV` and `WAIT` are the only ops that move time. Runners that cannot do zero-time register
access (RTL) take the cycles they need and deduct them from the next `ADV`/`WAIT`, and report
their own timestamps truthfully.

While the whole engine is idle, nothing observable depends on time. So for such runners,
register and memory ops issued while the engine is idle are free: they do not advance the
reported vector time. Idle means no channel is `BUSY` **and** the bus master has no burst in
flight. A leftover burst after an abort or reset (REGISTERS.md 5.2) is not idle: cycles spent
while it drains count. The cycle on which a `START` write is accepted is vector time "now".

Vector rules (the compiler enforces what it can, the generator enforces all):
- Memory ops touch only vector-platform RAM (`0x4000_0000`, 128 MiB).
- Vector-platform RAM reads as zero at the start of every vector. A runner whose platform
  preloads RAM (QEMU `virt` places its device tree at the base of RAM) must clear it first.
- `MR` is only issued when the result is defined by the spec (REGISTERS.md 4.5). In particular,
  never over the destination of a chunk that was in flight at an abort or reset.
- Vectors end idle: every channel not `BUSY`.

### PRNG for `MF`

xorshift32. `state = seed` (a seed of 0 is replaced by 1). For each byte: `state ^= state << 13;
state ^= state >> 17; state ^= state << 5;` (all mod 2^32), and the byte is `state & 0xFF`.

### Hash for `MR`

FNV-1a 64: `h = 0xcbf29ce484222325`; for each byte `h ^= byte; h *= 0x100000001b3` (mod 2^64).

### Result file (JSON lines)

Every runner writes one JSON object per line. `t` is simulated time in ns since the start of
the vector (integer).

```
{"k":"hdr","model":"qemu|sc-lt|sc-at|rtl","spec":"1.0","params":{"lat_rd":2,"lat_wr":2}}
{"k":"R","i":<op index>,"off":"0x104","val":"0x00000002","t":1230}
{"k":"MR","i":<op index>,"addr":"0x40001000","len":64,"hash":"0x...","hex":"..."}   (hex only if len<=64)
{"k":"irq","ch":0,"level":1,"t":1230}        every edge of every irq line, in time order
{"k":"WAIT","i":<op index>,"t":1230,"lines":"0x1","timeout":false}
{"k":"end","t":<final time>,"wall_s":<host seconds for the run>,"ops":<count>}
```

`i` is the zero-based index of the op in the `.vec` file, counting only op lines.

### Runner command line

Every model ships a runner with the same interface:

```
<runner> --vec in.vec --out out.jsonl [--param name=value ...]
```

Exit code 0 means the vector ran to `END`. A crash or protocol error is non-zero. Runners do no
checking; the harness compares.

| Model | Runner |
|---|---|
| QEMU | `qemu/run_vec.py` (speaks the qtest protocol to our built QEMU) |
| SystemC | `$CHIPSIM_WORK/out/systemc/chipsim_sc_vec --style lt|at [--quantum-ns N]` |
| RTL | `$CHIPSIM_WORK/out/rtl/chipsim_rtl_vec` |

## What the cross-check compares

- Exact: every `R` value, every `MR` hash, and per-channel irq edge sequences.
- With a stated tolerance: event times (`R`, `WAIT`, `irq` timestamps).
- Not compared: order of irq edges between different channels when their times are within
  tolerance.

## Bugs

Every real bug found while building this gets logged: symptom, which layer caught it (qtest,
cross-check, bare metal, dmatest, lint, review), root cause, fix. Each area appends to its own
file `docs/bugs/<area>.md`; they are merged into `docs/BUGS.md` at the end. Only real bugs.
Never invent one.

## Honesty rules

- It is a virtual platform. Nothing here runs on silicon, an FPGA or a commercial VDK. Never
  write that it does.
- Timing numbers compare models against each other and the spec, never real hardware.
- QEMU does not model caches. Make no cache-coherency claims.
- The register layout is our own. Do not copy a vendor layout, and do not name any SoC vendor
  or product family in this repo.
- Every number in a doc comes from a command that regenerates it, written next to it.

## Dev helper: `tools/wsl` (maintainers on macOS only)

The tree is edited on a Mac and built on a remote Ubuntu 24.04 (WSL2) box.

```
tools/wsl '<bash command>'         sync the working tree to ~/chipsim/src there, then run the command in it
tools/wsl --no-sync '<bash cmd>'   run without syncing
tools/wsl --pull <relpath>...      copy files or dirs from ~/chipsim/src back into this checkout
```

`CHIPSIM_WORK` is preset to `~/chipsim/work`. The remote `~/chipsim/src` is a snapshot that is
overwritten on every sync: never edit files there, and write run output only under `results/`
or `build/` (kept across syncs) or under `$CHIPSIM_WORK`.
