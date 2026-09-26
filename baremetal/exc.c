/* SPDX-License-Identifier: MIT */
#include "arch.h"
#include "console.h"
#include "exc.h"
#include "gic.h"

unsigned g_cur_el;

static volatile bool probe_armed;
static volatile bool probe_faulted;
static volatile uint64_t probe_esr;

static const char *const kind_names[4] = { "Synchronous", "IRQ", "FIQ", "SError" };
static const char *const group_names[4] = {
	"current EL, SP_EL0", "current EL, SP_ELx", "lower EL, AArch64", "lower EL, AArch32",
};

static uint64_t read_esr(void)
{
	return g_cur_el == 2 ? read_sysreg(esr_el2) : read_sysreg(esr_el1);
}

static uint64_t read_far(void)
{
	return g_cur_el == 2 ? read_sysreg(far_el2) : read_sysreg(far_el1);
}

void exc_dispatch(struct exc_frame *f, unsigned kind)
{
	unsigned group = kind >> 2, type = kind & 3;

	if (group == 1 && type == 1) {
		gic_handle_irq();
		return;
	}

	uint64_t esr = read_esr();

	if (group == 1 && type == 0 && probe_armed) {
		probe_armed = false;
		probe_faulted = true;
		probe_esr = esr;
		/*
		 * For a taken HVC the preferred return address is already the
		 * next instruction. For everything else we can see here (UNDEFINED,
		 * trapped SMC, data abort) ELR points at the faulting instruction.
		 */
		if (ESR_EC(esr) != EC_HVC64)
			f->elr += 4;
		return;
	}

	kprintf("\n*** unexpected exception: %s, %s, at EL%u\n",
		kind_names[type], group_names[group], g_cur_el);
	kprintf("    ESR=0x%08lx (EC=0x%02lx ISS=0x%07lx)\n", esr, ESR_EC(esr),
		esr & 0x1ffffff);
	kprintf("    ELR=0x%016lx FAR=0x%016lx SPSR=0x%08lx\n", f->elr, read_far(), f->spsr);
	kprintf("    x0=0x%lx x1=0x%lx x29=0x%lx x30=0x%lx\n", f->x[0], f->x[1], f->x[29],
		f->x[30]);
	test_fatal();
}

void probe_begin(void)
{
	probe_faulted = false;
	probe_esr = 0;
	probe_armed = true;
	dsb(sy);
}

bool probe_end(uint64_t *esr)
{
	probe_armed = false;
	if (esr)
		*esr = probe_esr;
	return probe_faulted;
}

uint32_t probe_read32(uintptr_t addr, bool *faulted, uint64_t *esr)
{
	uint32_t v = 0xdeadbeef;  /* left as-is if the load is skipped */

	probe_begin();
	__asm__ volatile("ldr %w0, [%1]" : "+r"(v) : "r"(addr) : "memory");
	*faulted = probe_end(esr);
	return v;
}

void panic(const char *fmt, ...)
{
	va_list ap;

	kprintf("\n*** panic: ");
	va_start(ap, fmt);
	kvprintf(fmt, ap);
	va_end(ap);
	kprintf("\n");
	test_fatal();
}
