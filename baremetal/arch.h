/* SPDX-License-Identifier: MIT */
/*
 * AArch64 helpers: system registers, barriers, MMIO accessors, generic timer.
 *
 * The test runs with the MMU off, so every data access is Device-nGnRnE
 * (Arm ARM D8.2.10, "Behavior of the stage 1 translation when disabled").
 * Unaligned accesses therefore fault: the build uses -mstrict-align and the
 * MMIO helpers below always issue single, naturally aligned accesses.
 */
#ifndef BM_ARCH_H
#define BM_ARCH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define read_sysreg(reg) ({                                         \
	uint64_t __v;                                               \
	__asm__ volatile("mrs %0, " #reg : "=r"(__v));              \
	__v;                                                        \
})

#define write_sysreg(reg, val)                                      \
	__asm__ volatile("msr " #reg ", %0" : : "r"((uint64_t)(val)) : "memory")

#define isb()     __asm__ volatile("isb" : : : "memory")
#define dsb(opt)  __asm__ volatile("dsb " #opt : : : "memory")

static inline uint32_t mmio_read32(uintptr_t addr)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
	return v;
}

static inline void mmio_write32(uintptr_t addr, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" : : "rZ"(v), "r"(addr) : "memory");
}

static inline uint64_t mmio_read64(uintptr_t addr)
{
	uint64_t v;
	__asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(addr) : "memory");
	return v;
}

static inline void mmio_write64(uintptr_t addr, uint64_t v)
{
	__asm__ volatile("str %0, [%1]" : : "rZ"(v), "r"(addr) : "memory");
}

/* PSTATE.I: mask / unmask IRQs at the CPU. Returns the previous DAIF. */
static inline uint64_t irq_mask_save(void)
{
	uint64_t daif = read_sysreg(daif);
	__asm__ volatile("msr daifset, #2" : : : "memory");
	return daif;
}

static inline void irq_restore(uint64_t daif)
{
	write_sysreg(daif, daif);
}

static inline void irq_enable(void)
{
	__asm__ volatile("msr daifclr, #2" : : : "memory");
}

static inline void cpu_relax(void)
{
	__asm__ volatile("yield" : : : "memory");
}

/* MPIDR_EL1 affinity packed as Aff3.Aff2.Aff1.Aff0 (the GICR_TYPER layout). */
static inline uint32_t mpidr_affinity(void)
{
	uint64_t m = read_sysreg(mpidr_el1);
	return (uint32_t)((m & 0xffffff) | (((m >> 32) & 0xff) << 24));
}

/*
 * Generic timer. CNTVCT_EL0 is readable at EL1 and EL2 in every launch mode
 * we support, so it is the time base for timeouts.
 */
static inline uint64_t timer_now(void)
{
	isb();
	return read_sysreg(cntvct_el0);
}

static inline uint64_t timer_freq(void)
{
	uint64_t f = read_sysreg(cntfrq_el0);
	return f ? f : 62500000;  /* QEMU virt default if firmware left it 0 */
}

static inline uint64_t timer_deadline_us(uint64_t us)
{
	return timer_now() + us * timer_freq() / 1000000;
}

static inline bool timer_expired(uint64_t deadline)
{
	return timer_now() >= deadline;
}

static inline void udelay(uint64_t us)
{
	uint64_t d = timer_deadline_us(us);
	while (!timer_expired(d))
		cpu_relax();
}

#endif /* BM_ARCH_H */
