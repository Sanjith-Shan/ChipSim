/* SPDX-License-Identifier: MIT */
/*
 * Exception vector tables for EL1 and EL2 (Arm ARM D1.10.2). start.S installs
 * the one for the entry EL. Every slot saves the full GPR frame plus
 * ELR/SPSR and calls exc_dispatch(frame, kind) in C, which may edit the
 * frame (e.g. step ELR past a probed instruction) before we ERET.
 *
 * kind = group * 4 + type
 *   group: 0 current EL/SP_EL0, 1 current EL/SP_ELx, 2 lower EL AArch64, 3 lower EL AArch32
 *   type:  0 sync, 1 IRQ, 2 FIQ, 3 SError
 * Only group 1 is expected (we run on SP_ELx and never drop to a lower EL).
 */

#define FRAME_SIZE	(34 * 8)	/* struct exc_frame in exc.h: x0-x30, elr, spsr, pad */

	.macro	vslot, el, kind
	.balign	0x80
	sub	sp, sp, #FRAME_SIZE
	stp	x0, x1, [sp, #16 * 0]
	mov	x1, #\kind
	b	exc_entry_el\el
	.endm

	.macro	vtable, el
	.section .text.vectors, "ax"
	.balign	0x800
	.global	vectors_el\el
vectors_el\el:
	vslot	\el, 0
	vslot	\el, 1
	vslot	\el, 2
	vslot	\el, 3
	vslot	\el, 4
	vslot	\el, 5
	vslot	\el, 6
	vslot	\el, 7
	vslot	\el, 8
	vslot	\el, 9
	vslot	\el, 10
	vslot	\el, 11
	vslot	\el, 12
	vslot	\el, 13
	vslot	\el, 14
	vslot	\el, 15

	.text
exc_entry_el\el:
	/* x0/x1 are saved by the slot; x1 now holds kind */
	stp	x2, x3, [sp, #16 * 1]
	stp	x4, x5, [sp, #16 * 2]
	stp	x6, x7, [sp, #16 * 3]
	stp	x8, x9, [sp, #16 * 4]
	stp	x10, x11, [sp, #16 * 5]
	stp	x12, x13, [sp, #16 * 6]
	stp	x14, x15, [sp, #16 * 7]
	stp	x16, x17, [sp, #16 * 8]
	stp	x18, x19, [sp, #16 * 9]
	stp	x20, x21, [sp, #16 * 10]
	stp	x22, x23, [sp, #16 * 11]
	stp	x24, x25, [sp, #16 * 12]
	stp	x26, x27, [sp, #16 * 13]
	stp	x28, x29, [sp, #16 * 14]
	mrs	x2, elr_el\el
	mrs	x3, spsr_el\el
	stp	x30, x2, [sp, #16 * 15]
	str	x3, [sp, #16 * 16]

	mov	x0, sp
	bl	exc_dispatch

	ldp	x30, x2, [sp, #16 * 15]
	ldr	x3, [sp, #16 * 16]
	msr	elr_el\el, x2
	msr	spsr_el\el, x3
	ldp	x0, x1, [sp, #16 * 0]
	ldp	x2, x3, [sp, #16 * 1]
	ldp	x4, x5, [sp, #16 * 2]
	ldp	x6, x7, [sp, #16 * 3]
	ldp	x8, x9, [sp, #16 * 4]
	ldp	x10, x11, [sp, #16 * 5]
	ldp	x12, x13, [sp, #16 * 6]
	ldp	x14, x15, [sp, #16 * 7]
	ldp	x16, x17, [sp, #16 * 8]
	ldp	x18, x19, [sp, #16 * 9]
	ldp	x20, x21, [sp, #16 * 10]
	ldp	x22, x23, [sp, #16 * 11]
	ldp	x24, x25, [sp, #16 * 12]
	ldp	x26, x27, [sp, #16 * 13]
	ldp	x28, x29, [sp, #16 * 14]
	add	sp, sp, #FRAME_SIZE
	eret
	.endm

	vtable	1
	vtable	2
