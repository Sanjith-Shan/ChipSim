/* SPDX-License-Identifier: MIT */
/*
 * Minimal driver for the ChipSim DMA engine (docs/REGISTERS.md, spec 1.0),
 * built on the generated include/chipsim_dma_regs.h.
 *
 * No cache maintenance anywhere: the test runs with the MMU and D-cache off
 * (start.S), so CPU accesses to descriptors and buffers go straight to RAM.
 * Ordering still matters: dma_start() issues a DSB so descriptor and buffer
 * stores are complete before the START write reaches the device.
 */
#ifndef BM_DMA_H
#define BM_DMA_H

#include <stdbool.h>
#include <stdint.h>
#include "arch.h"
#include "chipsim_dma_regs.h"

#define DMA_BASE		((uintptr_t)CSDMA_VIRT_BASE)
#define DMA_INTID(ch)		(32u + CSDMA_VIRT_SPI_BASE + (ch))  /* SPI n is INTID 32+n */

/* Descriptor (spec section 3): 32 bytes, 32-byte aligned, little-endian. */
struct csdma_desc {
	uint64_t src;
	uint64_t dst;
	uint32_t len;
	uint32_t flags;
	uint64_t next;
} __attribute__((aligned(CSDMA_DESC_ALIGN)));

_Static_assert(sizeof(struct csdma_desc) == CSDMA_DESC_SIZE, "descriptor is 32 bytes");

static inline uint32_t dma_read(uint32_t off) { return mmio_read32(DMA_BASE + off); }
static inline void dma_write(uint32_t off, uint32_t v) { mmio_write32(DMA_BASE + off, v); }
static inline uint32_t dma_ch_read(unsigned ch, uint32_t reg) { return dma_read(CSDMA_CH_REG(ch, reg)); }
static inline void dma_ch_write(unsigned ch, uint32_t reg, uint32_t v) { dma_write(CSDMA_CH_REG(ch, reg), v); }

static inline uint32_t dma_err_code(uint32_t ch_status)
{
	return (ch_status & CSDMA_CH_STATUS_ERR_MASK) >> CSDMA_CH_STATUS_ERR_SHIFT;
}

/* CH_STATUS value for a channel that failed with `code`. */
static inline uint32_t dma_status_error(uint32_t code)
{
	return CSDMA_CH_STATUS_ERROR | (code << CSDMA_CH_STATUS_ERR_SHIFT);
}

static inline uint64_t dma_addr(const void *p) { return (uintptr_t)p; }

/* Probe: 0 if ID/VERSION match, -1 if the ID read faulted, -2 on a mismatch. */
int dma_probe(uint32_t *id, uint64_t *esr);
void dma_soft_reset(void);

/* Descriptor helpers */
void dma_desc_set(struct csdma_desc *d, uint64_t src, uint64_t dst, uint32_t len,
		  uint32_t flags, uint64_t next);
/* Link d[0..n-1] in order and mark d[n-1] LAST (other flags kept). */
void dma_chain_link(struct csdma_desc *d, unsigned n);

/* CH_CTRL value: ENABLE plus BURST and DESC_IRQ_ALL. */
uint32_t dma_ctrl(unsigned burst, bool desc_irq_all);

/* Program CH_DESC with `head`, then write ctrl|ENABLE|START. */
void dma_start(unsigned ch, uint64_t head, uint32_t ctrl);
void dma_abort(unsigned ch, uint32_t ctrl);
/* Poll CH_STATUS until BUSY clears. 0 on success, -1 on timeout. *status = last CH_STATUS. */
int dma_wait_idle(unsigned ch, uint64_t timeout_us, uint32_t *status);

uint64_t dma_cur_desc(unsigned ch);
/* 64-bit PERF counters, read HI, LO, HI and retried on change (spec 7). */
uint64_t dma_perf_bytes(void);
uint64_t dma_perf_cycles(void);

/*
 * Interrupt-driven completion. One handler per channel line; it reads
 * IRQ_STATUS, keeps only its own channel's bits, records them and clears them
 * (W1C) so the level-sensitive line drops before the EOI.
 */
struct dma_irq_log {
	volatile uint32_t seen;   /* OR of this channel's IRQ_STATUS bits seen by the handler */
	volatile uint32_t calls;  /* handler invocations on this channel's line */
	volatile uint32_t empty;  /* invocations that found none of this channel's bits set */
};
extern struct dma_irq_log dma_irq_log[CSDMA_NUM_CH];

void dma_irq_install(void);
void dma_irq_log_clear(void);
/* Wait until the handler has seen any of `bits` for `ch`. 0 or -1 on timeout. */
int dma_wait_irq(unsigned ch, uint32_t bits, uint64_t timeout_us);

/*
 * Reference timing (spec 4.1 and 5.1, default LAT_RD/LAT_WR): cycles from
 * START until one descriptor completes, and for a whole linked chain.
 */
uint64_t dma_ref_desc_cycles(uint64_t src, uint64_t dst, uint32_t len, unsigned burst);
uint64_t dma_ref_chain_cycles(const struct csdma_desc *d, unsigned n, unsigned burst);

#endif
