# tools/regmap: single-source register map

`spec/chipsim_dma.yaml` describes the DMA block as data. Everything that names a register or a bit
is generated from it, so the models, driver, firmware, RTL and tools cannot drift apart.
docs/REGISTERS.md remains the prose spec; `check-docs` keeps its tables honest.

```
spec/chipsim_dma.yaml ──► model.py (load + validate) ──► symbols.py (all names, once)
                                                          ├─► include/chipsim_dma_regs.h     gen-c
                                                          ├─► include/chipsim_dma_pkg.sv     gen-sv
                                                          └─► tools/regmap/generated/...py   gen-py
                                  ├─► markdown tables (gen-md), docs/REGISTERS.md check (check-docs)
                                  └─► decode (registers, descriptors, traces)
```

Python 3.12, PyYAML. The generated Python module is stdlib only: `from tools.regmap import regs`.

## Commands (run from the repo root)

| Command | What it does |
|---|---|
| `python -m tools.regmap gen-all` | write the C header, SV package and Python module |
| `python -m tools.regmap gen-c` / `gen-sv` / `gen-py` | write one of them |
| `python -m tools.regmap check` | exit 1 if a generated file on disk is stale (CI) |
| `python -m tools.regmap check-docs [--doc F]` | exit 1 if docs/REGISTERS.md disagrees with the YAML |
| `python -m tools.regmap gen-md [-o F]` | register, enum, descriptor and timing tables as markdown |
| `python -m tools.regmap decode 0x144 0x304` | `CH1.CH_STATUS = 0x00000304: BUSY=0 DONE=0 ERROR=1 ERR_CODE=3 (DST_BUSERR)` |
| `python -m tools.regmap decode -w 0x100 0x3` | same, rendered as a write (`<-`) |
| `python -m tools.regmap decode --desc <64 hex>` | decode a descriptor (bytes in memory order) with warnings |
| `python -m tools.regmap decode --trace out.jsonl [--vec t.vec]` | annotate a result file; `--vec` interleaves the `W` ops |
| `python -m tools.regmap decode --trace qemu.log [--pattern RX]` | annotate text lines that match RX |
| `python -m pytest tools/regmap/tests` | tests |

`decode` takes window offsets or absolute addresses inside the virt window (`0x0B000000`).
For text traces the pattern has groups `(op, off, val)`, or named groups `op`/`off`/`val`; an
`op` starting with `w` marks a write. Default: `(read|write).*?(0x[0-9a-fA-F]+).*?(0x[0-9a-fA-F]+)`.
Lines that do not match are printed unchanged. `.vec` lines `W <off> <val>` are recognised too.

CI runs `check`, `check-docs` and the tests.

## Schema (version 1)

| Key | Contents |
|---|---|
| `block` | `name`, `title`, `spec_version`, `c_prefix` (CSDMA), `reg_width` (32), `window_size` |
| `constants` | list of `{name, value, description, format?}`; `format: hex` only changes how C prints it |
| `registers` | global registers (below), absolute offsets |
| `channels` | `name` (CH), `base`, `stride`, `count`, `registers` (offsets relative to the channel base) |
| `enums` | `NAME: {c_prefix, width, values: [{name, value, description}]}` |
| `descriptor` | `size`, `align`, `fields: [{name, offset, size (4/8), description, bits?}]`; `bits` are fields |
| `timing` | constants; `parameter: true` marks a model parameter (C name gets `_DEFAULT`) |
| `platform` | `virt` and `vector`: lists of constants (value may be a string) |

Register: `name`, `offset`, `access` (RO/RW/W1C/W1S), `reset`, `description` (one line), and
optionally `fields`, `constant: true` (RO value that never changes, emits `<REG>_VALUE`),
`same_layout_as: OTHER` (copy OTHER's fields with this register's access), `c_name` (stem for
field macros, e.g. `IRQ` for IRQ_STATUS).

Field: `name`, `bits` (`"hi:lo"` quoted, or a bit index), `description`, and optionally `access`
(defaults to the register's; only RW registers may mix), `reset` (default 0), `enum`,
`per_channel: true` (one bit per channel, emits `<stem>(ch)`), `c_name` (full macro stem).
Bits not covered by a field are RAZ/WI.

### What validation rejects

Unknown keys (typos), missing keys, bad names, multi-line descriptions, bad access types,
bit ranges outside the register or with hi < lo (and the unquoted `31:16` that YAML reads as a
base-60 number), overlapping or duplicate fields, field resets that do not fit, a register reset
that differs from its field resets, W1S fields with a non-zero reset, non-RW registers with mixed
field access, `constant` on a non-RO register, unaligned, duplicate or overlapping offsets,
channel registers outside the stride, global registers inside the channel block, channels past
the window, duplicate register or constant names, unknown or too-wide enums, duplicate enum names
or values, per-channel fields whose width is not the channel count, overlapping or overrunning
descriptor fields, and two generated symbols with the same name. Block invariants are checked too:
CAPS fields match NUM_CH / MAX_BURST_LOG2 / ADDR_BITS / BUS_BYTES, NUM_CH matches the channel
count, DESC_SIZE / DESC_ALIGN / REG_SIZE / VIRT_SIZE match the structure, and CH_DESC_HI
implements exactly ADDR_BITS - 32 bits.

### Generated names

Decided once in `symbols.py`. C adds the `CSDMA_` prefix; SV and Python use the bare name, and
the per-channel helpers become lower-case functions (`ch_base(n)`, `irq_done(ch)`).

| Item | Name |
|---|---|
| register offset | `<REG>` |
| constant register value | `<REG>_VALUE` |
| single-bit field | `<stem>` = `1 << bit` (SV also `<stem>_BIT`) |
| multi-bit field | `<stem>_SHIFT`, `<stem>_MASK` |
| per-channel field | `<stem>(ch)`, `<stem>_SHIFT`, `<stem>_MASK`, and `<REG c_name>_CH_ALL(ch)` |
| register with unused bits | `<REG c_name>_VALID_MASK` |
| register mixing RW with W1S etc. | `<REG c_name>_RW_MASK` (bits that read back) |
| enum value | `<c_prefix>_<VALUE>` (SV also a `typedef enum` with `_E` members) |
| descriptor | `DESC_<FIELD>` offsets; flag bits as single-bit fields |
| SV only | `<REG>_RESET` for every register |

`<stem>` is the field's `c_name`, default `<REG c_name>_<FIELD>`. The seeded header's 89 macros
are frozen by `tests/test_golden_header.py`: names may be added, never renamed or changed.

## Adding a register

1. Add it to `registers` (or `channels.registers`) in `spec/chipsim_dma.yaml` with its fields.
2. Describe it in docs/REGISTERS.md (table row and behaviour), bump the spec version and changelog.
3. `python -m tools.regmap gen-all && python -m tools.regmap check-docs`
4. `python -m pytest tools/regmap/tests`, then rebuild the models and driver that use it.
