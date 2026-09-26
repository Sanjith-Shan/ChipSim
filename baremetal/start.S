/* SPDX-License-Identifier: MIT */
/*
 * Entry point. Works when entered at EL2 (QEMU -kernel with virtualization=on,
 * or U-Boot "go" after TF-A) or at EL1 (QEMU -kernel without virtualization).
 * The test stays at the entry EL; nothing here drops or raises the EL.
 *
 * Entry state assumed: AArch64, any DAIF, MMU on or off. On exit to main():
 *   - DAIF all masked (main unmasks IRQ once the GIC is set up)
 *   - MMU and D-cache off at the entry EL. Data accesses are then Device-nGnRnE
 *     and coherent with the DMA master by construction, so the test needs no
 *     cache maintenance. (U-Boot's baremetal script already runs "dcache off",
 *     which cleans the cache; QEMU does not model caches either way.)
 *   - VBAR_ELx = our vector table, SP = __stack_top (SP_ELx), .bss zeroed
 *   - main(entry_el) is called with x0 = 1 or 2
 */

#define SCTLR_M		(1 << 0)	/* stage 1 MMU enable */
#define SCTLR_C		(1 << 2)	/* data cache enable */
#define SCTLR_WXN	(1 << 19)
#define SCTLR_EE	(1 << 25)	/* big-endian data at this EL */

/* HCR_EL2 (Arm ARM D13.2.48) */
#define HCR_RW		(1 << 31)	/* EL1 is AArch64 */
#define HCR_AMO		(1 << 5)	/* physical SError routed to EL2 */
#define HCR_IMO		(1 << 4)	/* physical IRQ routed to EL2 */
#define HCR_FMO		(1 << 3)	/* physical FIQ routed to EL2 */

/* ICC_SRE_ELx (GICv3 arch spec 12.2.19/12.2.20) */
#define ICC_SRE_SRE	(1 << 0)	/* use the system register CPU interface */
#define ICC_SRE_ENABLE	(1 << 3)	/* EL2 only: EL1 may set its own SRE */

/* PC-relative address of a symbol (+-4 GiB), independent of where we run. */
	.macro	adr_l, reg, sym
	adrp	\reg, \sym
	add	\reg, \reg, :lo12:\sym
	.endm

	.section .text.boot, "ax"
	.global	_start
_start:
	msr	daifset, #0xf
	mrs	x19, CurrentEL
	ubfx	x19, x19, #2, #2		/* x19 = entry EL, kept for main() */
	cmp	x19, #2
	b.eq	el2_setup
	cmp	x19, #1
	b.eq	el1_setup
	b	park				/* EL3/EL0 entry is not supported */

el2_setup:
	mrs	x0, sctlr_el2
	bic	x0, x0, #SCTLR_M
	bic	x0, x0, #SCTLR_C
	bic	x0, x0, #SCTLR_WXN
	bic	x0, x0, #SCTLR_EE
	msr	sctlr_el2, x0
	isb

	adr_l	x0, vectors_el2
	msr	vbar_el2, x0

	/*
	 * An interrupt that targets EL1 is never taken while the PE is at EL2
	 * (Arm ARM D1.3.6). Route physical IRQ/FIQ/SError to EL2 so the test
	 * takes them at the EL it runs at. TGE and E2H stay 0.
	 */
	mov	x0, #(HCR_AMO | HCR_IMO | HCR_FMO)
	orr	x0, x0, #HCR_RW
	msr	hcr_el2, x0

	mrs	x0, ICC_SRE_EL2
	orr	x0, x0, #ICC_SRE_SRE
	orr	x0, x0, #ICC_SRE_ENABLE
	msr	ICC_SRE_EL2, x0
	isb
	b	common_setup

el1_setup:
	mrs	x0, sctlr_el1
	bic	x0, x0, #SCTLR_M
	bic	x0, x0, #SCTLR_C
	bic	x0, x0, #SCTLR_WXN
	bic	x0, x0, #SCTLR_EE
	msr	sctlr_el1, x0
	isb

	adr_l	x0, vectors_el1
	msr	vbar_el1, x0

	mrs	x0, ICC_SRE_EL1
	orr	x0, x0, #ICC_SRE_SRE
	msr	ICC_SRE_EL1, x0
	isb

common_setup:
	msr	spsel, #1			/* run on SP_ELx, not SP_EL0 */
	adr_l	x0, __stack_top
	mov	sp, x0

	adr_l	x0, __bss_start
	adr_l	x1, __bss_end
1:	cmp	x0, x1
	b.hs	2f
	str	xzr, [x0], #8
	b	1b
2:
	mov	x0, x19
	bl	main
park:
	wfe
	b	park
