/* SPDX-License-Identifier: MIT */
/*
 * GICv3 on QEMU virt: distributor at 0x08000000, redistributors from
 * 0x080A0000. Register offsets are from the GICv3/v4 architecture
 * specification (Arm IHI 0069), chapter 12.
 *
 * Two security setups have to work:
 *  - QEMU -kernel, no EL3: the GIC has a single security state (GICD_CTLR.DS=1).
 *  - TF-A + U-Boot: we are Non-secure. TF-A has already set up the
 *    distributor and made the SGIs/PPIs/SPIs we use Group 1 Non-secure; our
 *    writes to Secure-only fields are ignored, which is what we want.
 * Everything is configured as Group 1 and taken as IRQ through ICC_IAR1_EL1.
 */
#include "arch.h"
#include "console.h"
#include "exc.h"
#include "gic.h"

#define GICD_BASE		0x08000000UL
#define GICR_BASE		0x080A0000UL

/* Distributor (12.9) */
#define GICD_CTLR		0x0000
#define GICD_IGROUPR		0x0080
#define GICD_ISENABLER		0x0100
#define GICD_ICENABLER		0x0180
#define GICD_ISPENDR		0x0200
#define GICD_ICPENDR		0x0280
#define GICD_IPRIORITYR		0x0400
#define GICD_ICFGR		0x0C00
#define GICD_IROUTER		0x6000
#define GICD_CTLR_RWP		(1u << 31)
#define GICD_CTLR_ARE_NS	(1u << 4)  /* "ARE" when DS=1; RAO on QEMU */
#define GICD_CTLR_GRP1		(1u << 1)  /* EnableGrp1 (DS=1) / EnableGrp1A (NS view) */

/* Redistributor: RD_base frame (12.10) then SGI_base frame at +64 KiB (12.11) */
#define GICR_CTLR		0x0000
#define GICR_TYPER		0x0008
#define GICR_WAKER		0x0014
#define GICR_SGI_OFFSET		0x10000
#define GICR_CTLR_RWP		(1u << 3)
#define GICR_TYPER_VLPIS	(1u << 1)
#define GICR_TYPER_LAST		(1u << 4)
#define GICR_WAKER_PSLEEP	(1u << 1)  /* ProcessorSleep */
#define GICR_WAKER_CASLEEP	(1u << 2)  /* ChildrenAsleep */
/* SGI_base frame uses the same offsets as the distributor for INTIDs 0..31 */

#define ICC_CTLR_EOIMODE	(1u << 1)

volatile uint32_t gic_irq_count[GIC_MAX_INTID];
volatile uint32_t gic_unhandled;

static irq_handler_t handlers[GIC_MAX_INTID];
static uintptr_t rd_base, sgi_base;

static void wait_rwp(uintptr_t reg, uint32_t bit)
{
	uint64_t d = timer_deadline_us(100000);

	while (mmio_read32(reg) & bit)
		if (timer_expired(d))
			panic("GIC: RWP stuck at 0x%lx", (uint64_t)reg);
}

static void find_redistributor(void)
{
	uint32_t aff = mpidr_affinity();
	uintptr_t rd = GICR_BASE;

	for (int i = 0; i < 64; i++) {
		uint64_t typer = mmio_read64(rd + GICR_TYPER);

		if ((uint32_t)(typer >> 32) == aff) {
			rd_base = rd;
			sgi_base = rd + GICR_SGI_OFFSET;
			return;
		}
		if (typer & GICR_TYPER_LAST)
			break;
		rd += (typer & GICR_TYPER_VLPIS) ? 0x40000 : 0x20000;
	}
	panic("GIC: no redistributor for affinity 0x%08x", aff);
}

/* Frame holding the per-INTID registers for this INTID: SGI_base or the distributor. */
static uintptr_t irq_frame(unsigned intid)
{
	return intid < 32 ? sgi_base : GICD_BASE;
}

static void set_bit_reg(uintptr_t base, unsigned intid)
{
	mmio_write32(base + (intid / 32) * 4, 1u << (intid % 32));
}

void gic_init(void)
{
	uint64_t d;

	find_redistributor();

	/* Wake this CPU's redistributor (12.11.39); a no-op if firmware already did. */
	mmio_write32(rd_base + GICR_WAKER, mmio_read32(rd_base + GICR_WAKER) & ~GICR_WAKER_PSLEEP);
	d = timer_deadline_us(100000);
	while (mmio_read32(rd_base + GICR_WAKER) & GICR_WAKER_CASLEEP)
		if (timer_expired(d))
			panic("GIC: redistributor did not wake");

	/* SGIs and PPIs: all disabled, Group 1, nothing pending. */
	mmio_write32(sgi_base + GICD_ICENABLER, 0xffffffff);
	wait_rwp(rd_base + GICR_CTLR, GICR_CTLR_RWP);
	mmio_write32(sgi_base + GICD_IGROUPR, 0xffffffff);
	mmio_write32(sgi_base + GICD_ICPENDR, 0xffffffff);

	/* Distributor: affinity routing, Group 1 forwarding on. */
	mmio_write32(GICD_BASE + GICD_CTLR,
		     mmio_read32(GICD_BASE + GICD_CTLR) | GICD_CTLR_ARE_NS | GICD_CTLR_GRP1);
	wait_rwp(GICD_BASE + GICD_CTLR, GICD_CTLR_RWP);

	/*
	 * CPU interface (12.2): accept every priority, no preemption groups,
	 * EOImode 0 (writing EOIR both drops priority and deactivates).
	 */
	write_sysreg(ICC_PMR_EL1, 0xff);
	write_sysreg(ICC_BPR1_EL1, 0);
	write_sysreg(ICC_CTLR_EL1, read_sysreg(ICC_CTLR_EL1) & ~ICC_CTLR_EOIMODE);
	write_sysreg(ICC_IGRPEN1_EL1, 1);
	isb();
}

void gic_config(unsigned intid, bool level, uint8_t prio, irq_handler_t fn)
{
	uintptr_t base = irq_frame(intid);
	uintptr_t reg;
	unsigned shift;

	if (intid >= GIC_MAX_INTID)
		panic("GIC: INTID %u out of range", intid);

	gic_disable(intid);
	handlers[intid] = fn;

	reg = base + GICD_IGROUPR + (intid / 32) * 4;
	mmio_write32(reg, mmio_read32(reg) | (1u << (intid % 32)));

	reg = base + GICD_IPRIORITYR + (intid & ~3u);
	shift = (intid & 3) * 8;
	mmio_write32(reg, (mmio_read32(reg) & ~(0xffu << shift)) | ((uint32_t)prio << shift));

	/* ICFGR: 2 bits per INTID, bit 1 = edge-triggered. SGIs are fixed edge. */
	if (intid >= 16) {
		reg = base + GICD_ICFGR + (intid / 16) * 4;
		shift = (intid % 16) * 2 + 1;
		mmio_write32(reg, (mmio_read32(reg) & ~(1u << shift)) | ((level ? 0u : 1u) << shift));
	}

	/* SPIs: route to this PE (GICD_IROUTER: Aff3 at [39:32], Aff2.Aff1.Aff0 at [23:0]). */
	if (intid >= 32) {
		uint32_t aff = mpidr_affinity();

		mmio_write64(GICD_BASE + GICD_IROUTER + intid * 8,
			     (aff & 0xffffff) | ((uint64_t)(aff >> 24) << 32));
	}

	set_bit_reg(base + GICD_ICPENDR, intid);
}

void gic_enable(unsigned intid)
{
	set_bit_reg(irq_frame(intid) + GICD_ISENABLER, intid);
}

void gic_disable(unsigned intid)
{
	set_bit_reg(irq_frame(intid) + GICD_ICENABLER, intid);
	if (intid < 32)
		wait_rwp(rd_base + GICR_CTLR, GICR_CTLR_RWP);
	else
		wait_rwp(GICD_BASE + GICD_CTLR, GICD_CTLR_RWP);
}

bool gic_pending(unsigned intid)
{
	uintptr_t reg = irq_frame(intid) + GICD_ISPENDR + (intid / 32) * 4;

	return (mmio_read32(reg) >> (intid % 32)) & 1;
}

void gic_send_sgi_self(unsigned intid)
{
	uint64_t m = read_sysreg(mpidr_el1);
	/* ICC_SGI1R_EL1 (12.2.23): Aff3 [55:48], Aff2 [39:32], INTID [27:24], Aff1 [23:16], TargetList [15:0] */
	uint64_t v = (((m >> 32) & 0xff) << 48) | (((m >> 16) & 0xff) << 32) |
		     ((uint64_t)(intid & 0xf) << 24) | (((m >> 8) & 0xff) << 16) |
		     (1u << (m & 0xf));

	dsb(sy);
	write_sysreg(ICC_SGI1R_EL1, v);
	isb();
}

/* Called from exc_dispatch for an IRQ at the current EL. */
void gic_handle_irq(void)
{
	for (;;) {
		uint64_t iar = read_sysreg(ICC_IAR1_EL1);
		unsigned intid = iar & 0xffffff;

		if (intid >= 1020)  /* 1023: nothing pending (any more) */
			break;
		if (intid < GIC_MAX_INTID && handlers[intid]) {
			gic_irq_count[intid]++;
			handlers[intid](intid);
		} else {
			/* Not ours: disable it so it cannot storm, and record it. */
			gic_unhandled++;
			set_bit_reg(irq_frame(intid) + GICD_ICENABLER, intid);
		}
		write_sysreg(ICC_EOIR1_EL1, iar);
	}
	isb();
}
