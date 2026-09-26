/* SPDX-License-Identifier: MIT */
/*
 * Load and link address 0x41000000: U-Boot runs "go 0x41000000" on the raw
 * baremetal.bin, and QEMU -kernel loads baremetal.elf at the same address.
 * The entry point must therefore be the first byte of the image.
 *
 * Memory use (virt RAM starts at 0x40000000; QEMU/U-Boot put the DTB there):
 *   0x41000000  image (.text, .rodata, .data, .bss), then a 64 KiB stack
 *   next 1 MiB  start of the DMA arena: 8 MiB of buffers and descriptors,
 *               never loaded or zeroed (tests fill what they use)
 * Everything stays inside the first 128 MiB of RAM, the RAM size of the
 * spec's vector platform (docs/REGISTERS.md section 8).
 */
OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

STACK_SIZE = 0x10000;
DMA_ARENA_SIZE = 0x800000;

SECTIONS
{
	. = 0x41000000;
	__image_start = .;

	.text : {
		KEEP(*(.text.boot))
		*(.text.vectors)
		*(.text .text.*)
	}

	.rodata : ALIGN(8) {
		*(.rodata .rodata.*)
	}

	.data : ALIGN(8) {
		*(.data .data.*)
	}
	__image_end = .;

	.bss (NOLOAD) : ALIGN(16) {
		__bss_start = .;
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(16);
		__bss_end = .;
	}

	.stack (NOLOAD) : ALIGN(16) {
		. += STACK_SIZE;
		__stack_top = .;
	}

	. = ALIGN(0x100000);
	__dma_arena_start = .;
	. += DMA_ARENA_SIZE;
	__dma_arena_end = .;

	ASSERT(__dma_arena_end <= 0x48000000, "DMA arena must stay inside the first 128 MiB of RAM")

	/DISCARD/ : {
		*(.comment) *(.note*) *(.eh_frame*) *(.interp) *(.dynamic)
	}
}
