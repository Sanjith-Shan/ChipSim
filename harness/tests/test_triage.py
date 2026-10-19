"""Triage helpers: register parsing (real QEMU output), symbolization with a fake nm table."""

from pathlib import Path

from harness.console import ConsoleLine
from harness.triage import (Image, Location, NmTable, diagnose, excerpt, parse_info_registers,
                            parse_xp, short_source, symbolize, uboot_reloc_addr)

DATA = Path(__file__).parent / "data"

# Shaped like `aarch64-linux-gnu-nm -n baremetal.elf` (addresses from the real image).
FAKE_NM_BAREMETAL = """\
                 U undefined_thing
0000000000000080 a SOME_CONSTANT
0000000041000000 T _start
0000000041001df0 T kvprintf
0000000041002490 T kprintf
00000000410024f0 t pl011_putc
0000000041008d60 B __bss_start
0000000041018f40 b stack_top
"""
FAKE_NM_BL1 = """\
0000000000000000 T bl1_entrypoint
0000000000004000 T bl1_main
0000000000006000 T __TEXT_END__
000000000e0ee000 B __BSS_END__
"""
FAKE_NM_BL31 = """\
000000000e090000 T bl31_entrypoint
000000000e090d00 T psci_cpu_wait
000000000e0a0000 T bl31_main
"""
FAKE_NM_UBOOT = """\
0000000000000000 T _start
0000000000012340 T serial_getc
0000000000020000 T board_init_r
"""


def images() -> list[Image]:
    return [
        Image("bl1.elf", Path("bl1.elf"), NmTable.parse(FAKE_NM_BL1)),
        Image("bl31.elf", Path("bl31.elf"), NmTable.parse(FAKE_NM_BL31)),
        Image("baremetal.elf", Path("bm.elf"), NmTable.parse(FAKE_NM_BAREMETAL)),
        Image("u-boot", Path("u-boot"), NmTable.parse(FAKE_NM_UBOOT), 0x7F48D000, "relocated"),
    ]


def test_parse_real_info_registers() -> None:
    cpus = parse_info_registers((DATA / "info_registers_a.txt").read_text())
    assert [c.cpu for c in cpus] == [0, 1]
    assert cpus[0].pc == 0x41001E24 and cpus[0].el == 2 and cpus[0].pstate == "EL2h"
    assert cpus[0].lr == 0x410024D8
    assert cpus[1].pc == 0x0E090D38 and cpus[1].el == 3


def test_parse_single_cpu_without_header() -> None:
    text = " PC=0000000041000010 X00=0\nX30=0000000041000000  SP=0\nPSTATE=600003c5 -Z-- EL1h\n"
    (c,) = parse_info_registers(text)
    assert (c.cpu, c.pc, c.el) == (0, 0x41000010, 1)


def test_nm_table_keeps_code_only() -> None:
    t = NmTable.parse(FAKE_NM_BAREMETAL)
    assert t.names == ["_start", "kvprintf", "kprintf", "pl011_putc"]
    assert t.lookup(0x41001E24) == ("kvprintf", 0x34)
    assert t.lookup(0x40FFFFFF) is None


def test_symbolize_picks_the_image_and_offset() -> None:
    loc = symbolize(0x41001E24, images(), lambda elf, a: f"baremetal/console.c:40 {elf}")
    assert (loc.image, loc.func, loc.off) == ("baremetal.elf", "kvprintf", 0x34)
    assert "baremetal/console.c:40" in loc.describe()


def test_bl1_bss_does_not_swallow_bl31() -> None:
    # BL1's BSS symbol sits above BL31's code; only text spans count.
    loc = symbolize(0x0E090D38, images())
    assert (loc.image, loc.func, loc.off) == ("bl31.elf", "psci_cpu_wait", 0x38)


def test_relocated_uboot_uses_its_offset() -> None:
    loc = symbolize(0x7F48D000 + 0x12348, images())
    assert (loc.image, loc.func, loc.off) == ("u-boot", "serial_getc", 8)
    assert "relocated" in loc.describe()


def test_unknown_address() -> None:
    assert symbolize(0xFFFF_0000_1234_0000, images()).describe().endswith("outside every known image)")


def test_uboot_reloc_from_console() -> None:
    lines = [ConsoleLine(0, "DRAM:  1 GiB"),
             ConsoleLine(0, "using memory 0x7e44d000-0x7f48d000 for malloc()")]
    assert uboot_reloc_addr(lines) == 0x7F48D000
    assert uboot_reloc_addr([]) is None


def test_short_source() -> None:
    assert short_source("/home/u/chipsim/src/baremetal/dma.c:88 (discriminator 1)") == "baremetal/dma.c:88"
    assert short_source("/w/src/linux/drivers/dma/dmatest.c:12") == "drivers/dma/dmatest.c:12"


def test_parse_xp() -> None:
    text = ("000000000b000000: 0x43534d44 0x00010000 0x08281004 0x00000000\n"
            "000000000b000010: 0x00000001 0x00000000\n")
    v = parse_xp(text)
    assert v[0x0B000000] == 0x43534D44 and v[0x0B000014] == 0 and len(v) == 6
    assert parse_xp("000000000b000000: Cannot access memory\n") == {}


def test_excerpt_takes_indented_block() -> None:
    qtree = "bus: main\n  dev: chipsim-dma, id \"\"\n    lat-rd = 2\n    fault-kind = \"none\"\n  dev: pl011\n"
    ex = excerpt(qtree, "chipsim")
    assert "fault-kind" in ex and "pl011" not in ex


def test_diagnose_sentence() -> None:
    from harness.triage import CpuState
    cpu = CpuState(0, 0x41001E24, 2)
    loc = Location(0x41001E24, "baremetal.elf", "dma_wait_done", 0x10, "baremetal/dma.c:88")
    s = diagnose("hang", [(cpu, loc, None)], "bare-metal test entry")
    assert s.startswith("hung at EL2 in dma_wait_done()+0x10 baremetal/dma.c:88")
    assert diagnose("crash", [], "U-Boot").startswith("QEMU exited")


def test_pstate_qemu11_is_64_bit() -> None:
    # QEMU 11 prints PSTATE with 16 hex digits (QEMU 8.2: 8); both must give the EL.
    text = ("CPU#0\n PC=0000000041001e24 X00=0\nX30=0000000041001000  SP=0\n"
            "PSTATE=0000000060000249 -ZC- NS EL2h     FPCR=00000000 FPSR=00000000\n"
            "CPU#1\n PC=000000000e090d38 X00=0\nPSTATE=00000000600002cd -ZC- EL3h    FPU disabled\n")
    a, b = parse_info_registers(text)
    assert (a.el, a.pstate, b.el, b.pstate) == (2, "EL2h", 3, "EL3h")
