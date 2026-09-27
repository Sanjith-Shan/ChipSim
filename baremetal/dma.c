/* SPDX-License-Identifier: MIT */
#include "arch.h"
#include "dma.h"
#include "exc.h"
#include "gic.h"
#include "lib.h"

#define DMA_IRQ_PRIO		0xa0
/* A handler that keeps finding its line high with nothing to clear disables it. */
#define DMA_IRQ_STORM_LIMIT	64

struct dma_irq_log dma_irq_log[CSDMA_NUM_CH];

int dma_probe(uint32_t *id, uint64_t *esr)
{
	bool faulted;

	*id = probe_read32(DMA_BASE + CSDMA_ID, &faulted, esr);
	if (faulted)
		return -1;
	if (*id != CSDMA_ID_VALUE || dma_read(CSDMA_VERSION) >> 16 != CSDMA_VERSION_VALUE >> 16)
		return -2;
	return 0;
}

void dma_soft_reset(void)
{
	dma_write(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
}

void dma_desc_set(struct csdma_desc *d, uint64_t src, uint64_t dst, uint32_t len,
		  uint32_t flags, uint64_t next)
{
	d->src = src;
	d->dst = dst;
	d->len = len;
	d->flags = flags;
	d->next = next;
}

void dma_chain_link(struct csdma_desc *d, unsigned n)
{
	for (unsigned i = 0; i + 1 < n; i++) {
		d[i].next = dma_addr(&d[i + 1]);
		d[i].flags &= ~CSDMA_DESC_F_LAST;
	}
	d[n - 1].next = 0;
	d[n - 1].flags |= CSDMA_DESC_F_LAST;
}

uint32_t dma_ctrl(unsigned burst, bool desc_irq_all)
{
	return CSDMA_CH_CTRL_ENABLE |
	       ((burst << CSDMA_CH_CTRL_BURST_SHIFT) & CSDMA_CH_CTRL_BURST_MASK) |
	       (desc_irq_all ? CSDMA_CH_CTRL_DESC_IRQ_ALL : 0);
}

void dma_start(unsigned ch, uint64_t head, uint32_t ctrl)
{
	dma_ch_write(ch, CSDMA_CH_DESC_LO, (uint32_t)head);
	dma_ch_write(ch, CSDMA_CH_DESC_HI, (uint32_t)(head >> 32));
	/* Descriptors and source data must be in memory before the engine fetches them. */
	dsb(sy);
	dma_ch_write(ch, CSDMA_CH_CTRL, ctrl | CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START);
}

void dma_abort(unsigned ch, uint32_t ctrl)
{
	dma_ch_write(ch, CSDMA_CH_CTRL, (ctrl & ~CSDMA_CH_CTRL_START) | CSDMA_CH_CTRL_ABORT);
}

int dma_wait_idle(unsigned ch, uint64_t timeout_us, uint32_t *status)
{
	uint64_t d = timer_deadline_us(timeout_us);
	uint32_t st;

	for (;;) {
		st = dma_ch_read(ch, CSDMA_CH_STATUS);
		if (!(st & CSDMA_CH_STATUS_BUSY))
			break;
		if (timer_expired(d)) {
			*status = st;
			return -1;
		}
		cpu_relax();
	}
	/* The engine's writes are complete once BUSY reads 0 (spec 4.4); order our reads after it. */
	dsb(sy);
	*status = st;
	return 0;
}

uint64_t dma_cur_desc(unsigned ch)
{
	return dma_ch_read(ch, CSDMA_CH_CUR_DESC_LO) |
	       ((uint64_t)dma_ch_read(ch, CSDMA_CH_CUR_DESC_HI) << 32);
}

static uint64_t read_split64(uint32_t lo_off, uint32_t hi_off)
{
	uint32_t hi, lo;

	do {
		hi = dma_read(hi_off);
		lo = dma_read(lo_off);
	} while (dma_read(hi_off) != hi);
	return ((uint64_t)hi << 32) | lo;
}

uint64_t dma_perf_bytes(void)
{
	return read_split64(CSDMA_PERF_BYTES_LO, CSDMA_PERF_BYTES_HI);
}

uint64_t dma_perf_cycles(void)
{
	return read_split64(CSDMA_PERF_CYCLES_LO, CSDMA_PERF_CYCLES_HI);
}

static void dma_irq_handler(unsigned intid)
{
	unsigned ch = intid - DMA_INTID(0);
	struct dma_irq_log *log = &dma_irq_log[ch];
	uint32_t st = dma_read(CSDMA_IRQ_STATUS) & CSDMA_IRQ_CH_ALL(ch);

	log->calls++;
	log->seen |= st;
	if (st) {
		/* W1C only this channel's bits: the line drops before the EOI. */
		dma_write(CSDMA_IRQ_STATUS, st);
	} else if (++log->empty >= DMA_IRQ_STORM_LIMIT) {
		/* Line high with no status bit of ours: a model bug; don't livelock. */
		gic_disable(intid);
	}
}

void dma_irq_install(void)
{
	for (unsigned ch = 0; ch < CSDMA_NUM_CH; ch++) {
		gic_config(DMA_INTID(ch), true, DMA_IRQ_PRIO, dma_irq_handler);
		gic_enable(DMA_INTID(ch));
	}
}

void dma_irq_log_clear(void)
{
	for (unsigned ch = 0; ch < CSDMA_NUM_CH; ch++) {
		dma_irq_log[ch].seen = 0;
		dma_irq_log[ch].calls = 0;
		dma_irq_log[ch].empty = 0;
	}
}

int dma_wait_irq(unsigned ch, uint32_t bits, uint64_t timeout_us)
{
	uint64_t d = timer_deadline_us(timeout_us);

	while (!(dma_irq_log[ch].seen & bits)) {
		if (timer_expired(d))
			return -1;
		cpu_relax();
	}
	dsb(sy);
	return 0;
}

uint64_t dma_ref_desc_cycles(uint64_t src, uint64_t dst, uint32_t len, unsigned burst)
{
	const uint64_t lat = CSDMA_LAT_RD_DEFAULT + CSDMA_LAT_WR_DEFAULT;
	uint32_t max_chunk = CSDMA_BUS_BYTES << MIN(burst, CSDMA_MAX_BURST_LOG2);
	uint64_t cycles = CSDMA_LAT_RD_DEFAULT + CSDMA_FETCH_BEATS + CSDMA_T_DEC;

	while (len) {
		uint32_t n = MIN(max_chunk, len);

		n = MIN(n, CSDMA_PAGE_SIZE - (uint32_t)(src % CSDMA_PAGE_SIZE));
		n = MIN(n, CSDMA_PAGE_SIZE - (uint32_t)(dst % CSDMA_PAGE_SIZE));
		cycles += lat + 2 * ((n + CSDMA_BUS_BYTES - 1) / CSDMA_BUS_BYTES);
		src += n;
		dst += n;
		len -= n;
	}
	return cycles;
}

uint64_t dma_ref_chain_cycles(const struct csdma_desc *d, unsigned n, unsigned burst)
{
	uint64_t cycles = 0;

	for (unsigned i = 0; i < n; i++)
		cycles += dma_ref_desc_cycles(d[i].src, d[i].dst, d[i].len, burst);
	return cycles;
}
