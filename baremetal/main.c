/* SPDX-License-Identifier: MIT */
/*
 * ChipSim bare-metal DMA bring-up test: entry from start.S, test runner,
 * final verdict line, power off.
 *
 * Built twice (Makefile): the standard suite, and with CHIPSIM_BM_FAULT_MODE
 * a recovery test meant for QEMU's fault-injection properties.
 */
#include "arch.h"
#include "console.h"
#include "dma.h"
#include "exc.h"
#include "gic.h"
#include "lib.h"
#include "power.h"
#include "test.h"

extern uint8_t __image_start[], __image_end[];

bool g_dma_present;

static const struct test_case *cur_test;
static int cur_ch = -1;
static bool cur_failed;
static unsigned n_run, n_failed;

static void print_name(void)
{
	console_puts(cur_test->name);
	if (cur_ch >= 0)
		kprintf("/ch%d", cur_ch);
}

void test_fail(const char *fmt, ...)
{
	va_list ap;

	if (cur_failed)  /* report the first failure only */
		return;
	cur_failed = true;
	console_puts("[FAIL] ");
	print_name();
	console_puts(": ");
	va_start(ap, fmt);
	kvprintf(fmt, ap);
	va_end(ap);
	console_puts("\n");
}

void test_info(const char *fmt, ...)
{
	va_list ap;

	console_puts("        ");
	va_start(ap, fmt);
	kvprintf(fmt, ap);
	va_end(ap);
	console_puts("\n");
}

static void print_verdict(void)
{
	if (n_failed)
		kprintf("CHIPSIM-BAREMETAL: FAIL (%u/%u)\n", n_failed, n_run);
	else
		kprintf("CHIPSIM-BAREMETAL: PASS (%u tests)\n", n_run);
}

/* Unexpected exception or panic: fail the running test, finish, power off. */
void test_fatal(void)
{
	if (cur_test) {
		test_fail("aborted by an unexpected exception or panic");
		n_run++;
		n_failed++;
		cur_test = NULL;
	} else {
		n_failed++;  /* outside any test: still never report PASS */
	}
	print_verdict();
	platform_poweroff();
}

static void run_one(const struct test_case *t, int ch)
{
	int rc;

	cur_test = t;
	cur_ch = ch;
	cur_failed = false;
	console_puts("[ RUN ] ");
	print_name();
	console_puts("\n");

	if (t->needs_dma && !g_dma_present) {
		test_fail("skipped: no ChipSim DMA block at 0x%08x", CSDMA_VIRT_BASE);
	} else {
		if (t->needs_dma && !t->no_setup)
			dma_test_setup();
		rc = t->fn(ch < 0 ? 0 : (unsigned)ch);
		if (rc && !cur_failed)
			test_fail("returned %d", rc);
	}

	n_run++;
	if (cur_failed) {
		n_failed++;
	} else {
		console_puts("[ OK ] ");
		print_name();
		console_puts("\n");
	}
	cur_test = NULL;
}

static void run_table(const struct test_case *tbl, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		if (tbl[i].per_channel)
			for (unsigned ch = 0; ch < CSDMA_NUM_CH; ch++)
				run_one(&tbl[i], (int)ch);
		else
			run_one(&tbl[i], -1);
	}
}

void main(unsigned long entry_el)
{
	g_cur_el = (unsigned)entry_el;
	console_init();

	kprintf("\nChipSim bare-metal DMA test (DMA spec 1.0, virtual platform)\n");
	kprintf("entry: EL%u, MMU off, D-cache off; image 0x%lx-0x%lx\n", g_cur_el,
		(uint64_t)(uintptr_t)__image_start, (uint64_t)(uintptr_t)__image_end);
#ifdef CHIPSIM_BM_FAULT_MODE
	kprintf("mode: fault-recovery (run with the QEMU device's fault-injection properties on)\n");
#else
	kprintf("mode: standard (fault injection must be off)\n");
#endif

	gic_init();
	dma_irq_install();
	irq_enable();
	__asm__ volatile("msr daifclr, #4" ::: "memory");  /* unmask SError too */

	run_table(platform_tests, platform_tests_count);
#ifdef CHIPSIM_BM_FAULT_MODE
	run_table(dma_fault_tests, dma_fault_tests_count);
#else
	run_table(dma_tests, dma_tests_count);
#endif

	print_verdict();
	platform_poweroff();
}
