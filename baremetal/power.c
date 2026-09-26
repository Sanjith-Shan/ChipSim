/* SPDX-License-Identifier: MIT */
/*
 * Power off so QEMU exits by itself in every launch mode:
 *
 *   launch                               entry EL   what answers PSCI
 *   TF-A + U-Boot "go"                   EL2        BL31 at EL3, via SMC
 *   -kernel, virtualization=on           EL2        QEMU's built-in PSCI, SMC conduit
 *   -kernel, no virtualization           EL1        QEMU's built-in PSCI, HVC conduit
 *   -kernel, -semihosting                any        semihosting SYS_EXIT as a fallback
 *
 * Rather than parse the DTB for /psci "method", try each conduit with the
 * exception probe armed: an SMC or HVC that nothing implements is UNDEFINED
 * and comes back as a probed fault. PSCI_VERSION is asked first so that a
 * conduit that exists but has no PSCI behind it (returns NOT_SUPPORTED) is
 * skipped. PSCI function IDs: Arm DEN 0022 (SMC32 calling convention).
 */
#include "arch.h"
#include "exc.h"
#include "power.h"

#define PSCI_VERSION		0x84000000u
#define PSCI_SYSTEM_OFF		0x84000008u

/* SMCCC v1.0 lets the callee clobber x0-x17; declare all of them. */
#define SMCCC_CALL(insn, fid) ({                                             \
	register uint64_t x0 __asm__("x0") = (fid);                          \
	__asm__ volatile(insn " #0"                                          \
			 : "+r"(x0)                                          \
			 :                                                   \
			 : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8",  \
			   "x9", "x10", "x11", "x12", "x13", "x14", "x15",   \
			   "x16", "x17", "memory");                          \
	x0;                                                                  \
})

static uint64_t smc_call(uint32_t fid) { return SMCCC_CALL("smc", fid); }
static uint64_t hvc_call(uint32_t fid) { return SMCCC_CALL("hvc", fid); }

static void try_psci_off(uint64_t (*call)(uint32_t))
{
	uint64_t ver;
	bool faulted;

	probe_begin();
	ver = call(PSCI_VERSION);
	faulted = probe_end(NULL);
	if (faulted || (int32_t)ver < 0)
		return;
	probe_begin();
	call(PSCI_SYSTEM_OFF);
	probe_end(NULL);
}

static void try_semihosting_exit(void)
{
	/* SYS_EXIT (0x18) with ADP_Stopped_ApplicationExit, exit code 0. */
	static uint64_t block[2] = { 0x20026, 0 };
	register uint64_t x0 __asm__("x0") = 0x18;
	register uint64_t x1 __asm__("x1") = (uintptr_t)block;

	probe_begin();
	__asm__ volatile("hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
	probe_end(NULL);
}

void platform_poweroff(void)
{
	try_psci_off(smc_call);
	/* At EL2 an HVC would only trap to ourselves; it is a conduit from EL1 only. */
	if (g_cur_el == 1)
		try_psci_off(hvc_call);
	try_semihosting_exit();
	for (;;)
		__asm__ volatile("wfi");
}
