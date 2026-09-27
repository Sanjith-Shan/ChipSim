/* SPDX-License-Identifier: MIT */
/* GICv3 driver: distributor, this CPU's redistributor, system-register CPU interface. */
#ifndef BM_GIC_H
#define BM_GIC_H

#include <stdbool.h>
#include <stdint.h>

#define GIC_MAX_INTID		64	/* SGIs, PPIs and SPIs 0..31: all we use */
#define GIC_SPURIOUS		1023

typedef void (*irq_handler_t)(unsigned intid);

/* Per-INTID count of acknowledged interrupts (for "the right line fired" checks). */
extern volatile uint32_t gic_irq_count[GIC_MAX_INTID];
/* Interrupts acknowledged with no handler installed. */
extern volatile uint32_t gic_unhandled;

void gic_init(void);
/* Group 1, given priority, routed to this CPU; level-sensitive or edge. Left disabled. */
void gic_config(unsigned intid, bool level, uint8_t prio, irq_handler_t fn);
void gic_enable(unsigned intid);
void gic_disable(unsigned intid);
/*
 * Pending state of an INTID. For a level-sensitive interrupt that is not
 * being handled this is the level of the input line, which lets the tests
 * see a device's interrupt output directly (GICv3 arch spec 4.1.2).
 */
bool gic_pending(unsigned intid);
void gic_send_sgi_self(unsigned intid);
void gic_handle_irq(void);

#endif
