# Bugs: register map and code generator (`spec/`, `tools/regmap/`, `include/`)

## Spec and header cross-check (2026-12-04)

How checked: `python -m tools.regmap check-docs` compares the tables in docs/REGISTERS.md
(2.1, 2.2, ERR_CODE, 3, 5) with `spec/chipsim_dma.yaml`. The golden test
(`tools/regmap/tests/test_golden_header.py`) proves that all 89 macros of the hand-seeded header
are regenerated with the same text. Every seeded value was also checked by hand against the spec
(CAPS = 0x08281004 decodes to 4 / 16 / 40 / 8, `IRQ_VALID_MASK` = 0x000F0F0F,
`CH_CTRL_RW_MASK` = 0x711, `CH_DESC_HI_MASK` = 0xFF for ADDR_BITS = 40).

Result: no disagreement between REGISTERS.md v1.0 and the seeded header, so no bug is logged.

### Ambiguities (not bugs, left for the spec owner)

1. `ID` reset 0x43534D44 is described as ASCII "CSMD". That is the order when the value is read
   most-significant byte first. In memory (little-endian) the bytes are "DMSC". The spec does not
   say which reading it means.
2. Section 3 says address bits above ADDR_BITS in "the head pointer" must be zero or the access
   is a bus error. `CH_DESC_HI` bits [31:8] are RAZ/WI (2.2), so the head pointer can never have
   such bits. The clause cannot be reached for the head pointer.
3. 2.2 says nothing about unused bits of `CAPS` ([7:4]) and `CH_STATUS` ([7:3], [31:12]). The
   YAML treats every bit outside a field as RAZ/WI, which is the obvious reading.
