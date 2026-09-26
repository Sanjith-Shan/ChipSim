/* SPDX-License-Identifier: MIT */
/* Exception handling: dispatch from vectors.S, probed accesses, panic. */
#ifndef BM_EXC_H
#define BM_EXC_H

#include <stdbool.h>
#include <stdint.h>

/* Saved by vectors.S; layout must match FRAME_SIZE there. */
struct exc_frame {
	uint64_t x[31];
	uint64_t elr;
	uint64_t spsr;
	uint64_t pad;
};

/* ESR_ELx.EC values used here (Arm ARM D17.2.37) */
#define EC_UNKNOWN	0x00	/* includes UNDEFINED instructions */
#define EC_HVC64	0x16
#define EC_SMC64	0x17
#define EC_DABT_CUR	0x25	/* data abort taken without a change in EL */
#define ESR_EC(esr)	(((esr) >> 26) & 0x3f)
#define ESR_DFSC(esr)	((esr) & 0x3f)
#define DFSC_SEA	0x10	/* synchronous external abort, not on a table walk */

/* EL the test was entered at and runs at (1 or 2). Set first thing in main(). */
extern unsigned g_cur_el;

void exc_dispatch(struct exc_frame *f, unsigned kind);

/*
 * Probing: between probe_begin() and probe_end(), a synchronous exception
 * does not kill the test. The handler records ESR, skips the faulting
 * instruction and returns. probe_end() reports whether one happened.
 * Used to detect a missing device (bus error on read) and to find a working
 * PSCI conduit (SMC/HVC are UNDEFINED where nothing implements them).
 */
void probe_begin(void);
bool probe_end(uint64_t *esr);
uint32_t probe_read32(uintptr_t addr, bool *faulted, uint64_t *esr);

/* Called on unrecoverable errors: report, print the FAIL summary, power off. */
void panic(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* Provided by the test runner: print the final FAIL line and power off. */
void test_fatal(void) __attribute__((noreturn));

#endif
