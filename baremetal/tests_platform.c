/* SPDX-License-Identifier: MIT */
/*
 * Platform self-tests: prove the exception vectors, the GIC and the IRQ path
 * with things every QEMU virt has (an SGI and the generic timer PPI), before
 * any DMA test relies on them. These pass on a stock QEMU too.
 */
#include "arch.h"
#include "console.h"
#include "exc.h"
#include "gic.h"
#include "lib.h"
#include "test.h"

#define SGI_TEST_INTID		1
#define CNTP_INTID		30	/* EL1 physical timer, PPI 14 (virt DT "arm,armv8-timer") */
#define CNTP_CTL_ENABLE		(1u << 0)
#define CNTP_CTL_IMASK		(1u << 1)
#define CNTP_CTL_ISTATUS	(1u << 2)

/* Address the DMA error tests use as "outside RAM" (spec section 8). */
#define HOLE_ADDR		0x80000000UL

static int t_sync_exceptions(unsigned ch)
{
	uint64_t esr;
	bool faulted;

	(void)ch;
	probe_begin();
	__asm__ volatile(".inst 0x00000000");  /* UDF #0 */
	faulted = probe_end(&esr);
	CHECK(faulted, "UDF #0 did not trap");
	CHECK_EQ("ESR.EC after UDF", ESR_EC(esr), EC_UNKNOWN);

	probe_read32(HOLE_ADDR, &faulted, &esr);
	CHECK(faulted, "CPU read of 0x%lx did not abort: the DMA error tests need it outside RAM (-m 1G)",
	      HOLE_ADDR);
	CHECK_EQ("ESR.EC after load from a hole", ESR_EC(esr), EC_DABT_CUR);
	CHECK_EQ("ESR.DFSC after load from a hole", ESR_DFSC(esr), DFSC_SEA);
	test_info("UDF -> EC 0x%02lx; load from 0x%lx -> EC 0x%02lx DFSC 0x%02lx (external abort)",
		  (uint64_t)EC_UNKNOWN, HOLE_ADDR, (uint64_t)EC_DABT_CUR, (uint64_t)DFSC_SEA);
	return 0;
}

static volatile unsigned sgi_hits;

static void sgi_handler(unsigned intid)
{
	(void)intid;
	sgi_hits++;
}

static int t_gic_sgi(unsigned ch)
{
	uint32_t before = gic_irq_count[SGI_TEST_INTID];
	uint64_t d;

	(void)ch;
	sgi_hits = 0;
	gic_config(SGI_TEST_INTID, false, 0x80, sgi_handler);
	gic_enable(SGI_TEST_INTID);
	gic_send_sgi_self(SGI_TEST_INTID);
	d = timer_deadline_us(10000);
	while (!sgi_hits && !timer_expired(d))
		cpu_relax();
	udelay(100);
	gic_disable(SGI_TEST_INTID);
	CHECK(sgi_hits == 1, "SGI %u handler ran %u times, expected 1", SGI_TEST_INTID, sgi_hits);
	CHECK_EQ("acknowledged SGIs", gic_irq_count[SGI_TEST_INTID] - before, 1);
	return 0;
}

static volatile unsigned timer_hits;

static void timer_handler(unsigned intid)
{
	(void)intid;
	timer_hits++;
	/* Mask the timer output: the level-sensitive PPI drops before the EOI. */
	write_sysreg(cntp_ctl_el0, CNTP_CTL_ENABLE | CNTP_CTL_IMASK);
	isb();
}

/*
 * Also validates the method the DMA tests use to watch an interrupt line:
 * with PSTATE.I set, a level-sensitive input that is high shows as pending
 * in the GIC, and stops being pending once the source drops it.
 */
static int t_gic_timer_ppi(unsigned ch)
{
	uint64_t daif, d;
	bool pending;

	(void)ch;
	timer_hits = 0;
	gic_config(CNTP_INTID, true, 0x80, timer_handler);
	gic_enable(CNTP_INTID);

	daif = irq_mask_save();
	write_sysreg(cntp_tval_el0, timer_freq() / 10000);  /* 100 us */
	write_sysreg(cntp_ctl_el0, CNTP_CTL_ENABLE);
	isb();
	d = timer_deadline_us(100000);
	while (!(read_sysreg(cntp_ctl_el0) & CNTP_CTL_ISTATUS) && !timer_expired(d))
		cpu_relax();
	pending = gic_pending(CNTP_INTID);
	irq_restore(daif);

	d = timer_deadline_us(100000);
	while (!timer_hits && !timer_expired(d))
		cpu_relax();
	udelay(200);
	write_sysreg(cntp_ctl_el0, 0);
	gic_disable(CNTP_INTID);

	CHECK(pending, "timer fired (ISTATUS=1) but INTID %u is not pending with IRQs masked",
	      CNTP_INTID);
	CHECK(timer_hits == 1, "timer handler ran %u times, expected 1", timer_hits);
	CHECK(!gic_pending(CNTP_INTID), "INTID %u still pending after the source dropped it",
	      CNTP_INTID);
	return 0;
}

const struct test_case platform_tests[] = {
	{ .name = "sync_exceptions", .fn = t_sync_exceptions },
	{ .name = "gic_sgi", .fn = t_gic_sgi },
	{ .name = "gic_timer_ppi", .fn = t_gic_timer_ppi },
};
const unsigned platform_tests_count = ARRAY_SIZE(platform_tests);
