"""Golden header: every macro of the hand-seeded header must survive, with the same value.

Other components compiled against the seed (include/chipsim_dma_regs.h as first committed), so
macros may be added but never renamed, dropped or changed. SEED is a frozen snapshot of it.
"""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

from tools.regmap import backends
from tools.regmap.cli import OUTPUTS

# (name with parameter list, value expression) exactly as in the seeded header.
SEED: list[tuple[str, str]] = [
    ('CSDMA_REG_SIZE', '0x1000u'),
    ('CSDMA_NUM_CH', '4u'),
    ('CSDMA_MAX_CHAIN', '256u'),
    ('CSDMA_DESC_SIZE', '32u'),
    ('CSDMA_DESC_ALIGN', '32u'),
    ('CSDMA_ADDR_ALIGN', '8u'),
    ('CSDMA_ADDR_BITS', '40u'),
    ('CSDMA_BUS_BYTES', '8u'),
    ('CSDMA_MAX_BURST_LOG2', '4u'),
    ('CSDMA_PAGE_SIZE', '4096u'),
    ('CSDMA_ID', '0x000u'),
    ('CSDMA_VERSION', '0x004u'),
    ('CSDMA_CAPS', '0x008u'),
    ('CSDMA_SOFT_RESET', '0x00Cu'),
    ('CSDMA_IRQ_STATUS', '0x010u'),
    ('CSDMA_IRQ_MASK', '0x014u'),
    ('CSDMA_PERF_CYCLES_LO', '0x020u'),
    ('CSDMA_PERF_CYCLES_HI', '0x024u'),
    ('CSDMA_PERF_BYTES_LO', '0x028u'),
    ('CSDMA_PERF_BYTES_HI', '0x02Cu'),
    ('CSDMA_ID_VALUE', '0x43534D44u'),
    ('CSDMA_VERSION_VALUE', '0x00010000u'),
    ('CSDMA_CAPS_VALUE', '0x08281004u'),
    ('CSDMA_CAPS_NUM_CH_SHIFT', '0'),
    ('CSDMA_CAPS_NUM_CH_MASK', '0x0000000Fu'),
    ('CSDMA_CAPS_MAX_BURST_SHIFT', '8'),
    ('CSDMA_CAPS_MAX_BURST_MASK', '0x0000FF00u'),
    ('CSDMA_CAPS_ADDR_BITS_SHIFT', '16'),
    ('CSDMA_CAPS_ADDR_BITS_MASK', '0x00FF0000u'),
    ('CSDMA_CAPS_BUS_BYTES_SHIFT', '24'),
    ('CSDMA_CAPS_BUS_BYTES_MASK', '0xFF000000u'),
    ('CSDMA_SOFT_RESET_RST', '(1u << 0)'),
    ('CSDMA_IRQ_DONE(ch)', '(1u << (ch))'),
    ('CSDMA_IRQ_DESC(ch)', '(1u << (8 + (ch)))'),
    ('CSDMA_IRQ_ERR(ch)', '(1u << (16 + (ch)))'),
    ('CSDMA_IRQ_CH_ALL(ch)', '(CSDMA_IRQ_DONE(ch) | CSDMA_IRQ_DESC(ch) | CSDMA_IRQ_ERR(ch))'),
    ('CSDMA_IRQ_VALID_MASK', '0x000F0F0Fu'),
    ('CSDMA_CH_BASE(n)', '(0x100u + (n) * 0x40u)'),
    ('CSDMA_CH_STRIDE', '0x40u'),
    ('CSDMA_CH_CTRL', '0x00u'),
    ('CSDMA_CH_STATUS', '0x04u'),
    ('CSDMA_CH_DESC_LO', '0x08u'),
    ('CSDMA_CH_DESC_HI', '0x0Cu'),
    ('CSDMA_CH_CUR_DESC_LO', '0x10u'),
    ('CSDMA_CH_CUR_DESC_HI', '0x14u'),
    ('CSDMA_CH_BYTES_DONE', '0x18u'),
    ('CSDMA_CH_DESC_COUNT', '0x1Cu'),
    ('CSDMA_CH_REG(n, r)', '(CSDMA_CH_BASE(n) + (r))'),
    ('CSDMA_CH_CTRL_ENABLE', '(1u << 0)'),
    ('CSDMA_CH_CTRL_START', '(1u << 1)'),
    ('CSDMA_CH_CTRL_ABORT', '(1u << 2)'),
    ('CSDMA_CH_CTRL_DESC_IRQ_ALL', '(1u << 4)'),
    ('CSDMA_CH_CTRL_BURST_SHIFT', '8'),
    ('CSDMA_CH_CTRL_BURST_MASK', '0x00000700u'),
    ('CSDMA_CH_CTRL_RW_MASK', '0x00000711u'),
    ('CSDMA_CH_STATUS_BUSY', '(1u << 0)'),
    ('CSDMA_CH_STATUS_DONE', '(1u << 1)'),
    ('CSDMA_CH_STATUS_ERROR', '(1u << 2)'),
    ('CSDMA_CH_STATUS_ERR_SHIFT', '8'),
    ('CSDMA_CH_STATUS_ERR_MASK', '0x00000F00u'),
    ('CSDMA_CH_DESC_HI_MASK', '0x000000FFu'),
    ('CSDMA_ERR_NONE', '0u'),
    ('CSDMA_ERR_DESC_BUSERR', '1u'),
    ('CSDMA_ERR_SRC_BUSERR', '2u'),
    ('CSDMA_ERR_DST_BUSERR', '3u'),
    ('CSDMA_ERR_DESC_ALIGN', '4u'),
    ('CSDMA_ERR_ZERO_LEN', '5u'),
    ('CSDMA_ERR_CHAIN_LEN', '6u'),
    ('CSDMA_ERR_ABORTED', '7u'),
    ('CSDMA_ERR_ADDR_ALIGN', '8u'),
    ('CSDMA_DESC_SRC', '0x00u'),
    ('CSDMA_DESC_DST', '0x08u'),
    ('CSDMA_DESC_LEN', '0x10u'),
    ('CSDMA_DESC_FLAGS', '0x14u'),
    ('CSDMA_DESC_NEXT', '0x18u'),
    ('CSDMA_DESC_F_LAST', '(1u << 0)'),
    ('CSDMA_DESC_F_IRQ', '(1u << 1)'),
    ('CSDMA_CLK_PERIOD_NS', '10u'),
    ('CSDMA_LAT_RD_DEFAULT', '2u'),
    ('CSDMA_LAT_WR_DEFAULT', '2u'),
    ('CSDMA_T_DEC', '2u'),
    ('CSDMA_FETCH_BEATS', '4u'),
    ('CSDMA_VIRT_BASE', '0x0B000000u'),
    ('CSDMA_VIRT_SPI_BASE', '12u'),
    ('CSDMA_COMPATIBLE', '"chipsim,dma-1.0"'),
    ('CSDMA_VEC_RAM_BASE', '0x40000000u'),
    ('CSDMA_VEC_RAM_SIZE', '0x08000000u'),
    ('CSDMA_VEC_FAULT_BASE', '0x80000000u'),
    ('CSDMA_VEC_FAULT_SIZE', '0x10000000u'),
]

_DEFINE = re.compile(r"^#define\s+(CSDMA_\w+(?:\([^)]*\))?)\s+(.*?)\s*(?:/\*.*\*/)?$")


def parse_defines(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if m := _DEFINE.match(line):
            out[m[1]] = " ".join(m[2].split())
    return out


@pytest.fixture(scope="module")
def generated(spec) -> dict[str, str]:
    return parse_defines(backends.gen_c(spec))


def test_seed_snapshot_is_complete():
    assert len(SEED) == 89
    assert len({name for name, _ in SEED}) == len(SEED)


@pytest.mark.parametrize("name,value", SEED, ids=[n for n, _ in SEED])
def test_seed_macro_kept(generated, name: str, value: str):
    assert name in generated, f"{name} was dropped or its parameters changed"
    assert generated[name] == value, f"{name}: seed {value!r}, generated {generated[name]!r}"


def test_output_is_deterministic(spec):
    assert backends.gen_c(spec) == backends.gen_c(spec)
    assert backends.gen_sv(spec) == backends.gen_sv(spec)
    assert backends.gen_py(spec) == backends.gen_py(spec)


def test_header_on_disk_is_current(spec):
    path, gen = OUTPUTS["gen-c"]
    assert path.read_text() == gen(spec), "run: python -m tools.regmap gen-c"


@pytest.mark.skipif(not (shutil.which("clang") or shutil.which("gcc")), reason="no C compiler")
def test_header_compiles_with_seed_values(tmp_path: Path):
    """The C compiler agrees with the seed values, and the header is warning-free C11."""
    cc = shutil.which("clang") or shutil.which("gcc")
    checks = []
    for name, value in SEED:
        if "(" in name or value.startswith('"'):
            continue
        checks.append(f"_Static_assert({name} == {value}, \"{name}\");")
    checks += [
        "_Static_assert(CSDMA_CH_REG(3, CSDMA_CH_DESC_COUNT) == 0x1DCu, \"ch_reg\");",
        "_Static_assert(CSDMA_IRQ_CH_ALL(2) == 0x00040404u, \"irq_ch_all\");",
    ]
    src = tmp_path / "t.c"
    src.write_text('#include "chipsim_dma_regs.h"\n' + "\n".join(checks) + "\n"
                   'static const char *c = CSDMA_COMPATIBLE;\nint main(void) { return c[0] != \'c\'; }\n')
    include = OUTPUTS["gen-c"][0].parent
    res = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(include),
                          "-o", str(tmp_path / "t"), str(src)], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
