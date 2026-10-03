/*
 * el_probe: smallest possible "bare-metal test" for checking the baremetal boot path.
 * Built by scripts/build_uboot.sh into $CHIPSIM_WORK/out/el_probe.bin, linked for 0x41000000.
 *
 *   scripts/run_boot.sh baremetal --bin $CHIPSIM_WORK/out/el_probe.bin
 *
 * Prints "el_probe: CurrentEL=<n> MMU=<0|1>" on the PL011 at 0x09000000 (polling, no init:
 * U-Boot left it configured), then asks PSCI (BL31, via SMC) for SYSTEM_OFF, so QEMU exits.
 * MMU is SCTLR_ELx.M of the EL it runs at (EL2 expected: reads SCTLR_EL2; EL1: SCTLR_EL1).
 */
	.equ	UART_DR, 0x09000000
	.equ	UART_FR, 0x09000018
	.equ	PSCI_SYSTEM_OFF, 0x84000008

	.text
	.global	_start
_start:
	adr	x1, msg
	bl	puts
	mrs	x2, CurrentEL
	ubfx	x2, x2, #2, #2		/* EL number */
	add	w0, w2, #'0'
	bl	putc
	adr	x1, msg_mmu
	bl	puts
	cmp	x2, #2
	b.ne	1f
	mrs	x3, sctlr_el2
	b	2f
1:	mrs	x3, sctlr_el1
2:	and	w0, w3, #1
	add	w0, w0, #'0'
	bl	putc
	mov	w0, #'\r'
	bl	putc
	mov	w0, #'\n'
	bl	putc
	ldr	x0, =PSCI_SYSTEM_OFF
	smc	#0
3:	wfi
	b	3b

/* putc(w0): wait while TX FIFO full (FR bit 5), then write DR. Clobbers x9, x10. */
putc:
	ldr	x9, =UART_FR
4:	ldr	w10, [x9]
	tbnz	w10, #5, 4b
	ldr	x9, =UART_DR
	str	w0, [x9]
	ret

/* puts(x1): NUL-terminated string. Clobbers x0, x1, x9, x10, x11. */
puts:
	mov	x11, x30
5:	ldrb	w0, [x1], #1
	cbz	w0, 6f
	bl	putc
	b	5b
6:	mov	x30, x11
	ret

msg:	.asciz	"el_probe: CurrentEL="
msg_mmu: .asciz	" MMU="
	.balign	8
	.ltorg
