/* SPDX-License-Identifier: MIT */
/*
 * DMA engine tests, written against docs/REGISTERS.md (spec 1.0). Section
 * numbers in comments refer to that document.
 *
 * Every test starts from a soft-reset block, an empty DMA arena and clear
 * interrupt logs (dma_test_setup). "Outside RAM" is 0x80000000, the spec's
 * fault window; with -m 1G it is a hole on QEMU virt (checked by the
 * sync_exceptions platform test).
 */
#include "arch.h"
#include "console.h"
#include "dma.h"
#include "exc.h"
#include "gic.h"
#include "lib.h"
#include "test.h"

#define POISON		0xee			/* destination fill: "not written by the DMA" */
#define GUARD		64			/* poison bytes checked after each destination */
#define FAULT_ADDR	((uint64_t)CSDMA_VEC_FAULT_BASE)
#define T_SHORT_US	200000			/* generous bound for transfers of a few KiB */
#define T_LONG_US	2000000

#define IRQ_ST(ch)	(dma_read(CSDMA_IRQ_STATUS) & CSDMA_IRQ_CH_ALL(ch))

/* ---------------------------------------------------------------- helpers */

void dma_test_setup(void)
{
	dma_soft_reset();
	dma_irq_log_clear();
	arena_reset();
}

static uint8_t *alloc_buf(size_t n)
{
	return arena_alloc(n, 64);
}

static struct csdma_desc *alloc_desc(unsigned n)
{
	return arena_alloc(n * sizeof(struct csdma_desc), CSDMA_DESC_ALIGN);
}

static uint8_t *alloc_dst(size_t n)
{
	uint8_t *p = alloc_buf(n + GUARD);

	memset(p, POISON, n + GUARD);
	return p;
}

static int check_copy(const char *what, const uint8_t *dst, const uint8_t *src, size_t len,
		      size_t guard)
{
	long i = mem_first_diff(dst, src, len);

	CHECK(i < 0, "%s: byte %ld of %lu differs: 0x%02x, expected 0x%02x", what, i,
	      (uint64_t)len, dst[i], src[i]);
	i = mem_first_not(dst + len, POISON, guard);
	CHECK(i < 0, "%s: byte %ld past the end was written (0x%02x)", what, i, dst[len + i]);
	return 0;
}

static int expect_reg(int ch, const char *name, uint32_t off, uint32_t expected)
{
	uint32_t v = dma_read(off);

	if (v == expected)
		return 0;
	if (ch >= 0)
		test_fail("ch%d %s = 0x%08x, expected 0x%08x", ch, name, v, expected);
	else
		test_fail("%s = 0x%08x, expected 0x%08x", name, v, expected);
	return -1;
}

#define EXPECT_CH(ch, reg, val)	TRY(expect_reg((int)(ch), #reg, CSDMA_CH_REG(ch, CSDMA_##reg), (val)))
#define EXPECT(reg, val)	TRY(expect_reg(-1, #reg, CSDMA_##reg, (val)))

/* Wait for the channel to go idle and check CH_STATUS. */
static int wait_status(unsigned ch, uint32_t expected, uint64_t timeout_us)
{
	uint32_t st;

	CHECK(dma_wait_idle(ch, timeout_us, &st) == 0,
	      "ch%u still BUSY after %lu us (CH_STATUS=0x%08x BYTES_DONE=%u DESC_COUNT=%u)", ch,
	      timeout_us, st, dma_ch_read(ch, CSDMA_CH_BYTES_DONE),
	      dma_ch_read(ch, CSDMA_CH_DESC_COUNT));
	CHECK(st == expected, "ch%u CH_STATUS = 0x%08x, expected 0x%08x (ERR_CODE %u)", ch, st,
	      expected, dma_err_code(st));
	return 0;
}

static int wait_irq(unsigned ch, uint32_t bits, const char *what)
{
	if (dma_wait_irq(ch, bits, T_SHORT_US) == 0)
		return 0;
	test_fail("no %s interrupt on INTID %u: IRQ_STATUS=0x%08x IRQ_MASK=0x%08x CH_STATUS=0x%08x "
		  "line pending=%d, handler calls ch0..3 = %u %u %u %u", what, DMA_INTID(ch),
		  dma_read(CSDMA_IRQ_STATUS), dma_read(CSDMA_IRQ_MASK),
		  dma_ch_read(ch, CSDMA_CH_STATUS), gic_pending(DMA_INTID(ch)),
		  dma_irq_log[0].calls, dma_irq_log[1].calls, dma_irq_log[2].calls,
		  dma_irq_log[3].calls);
	return -1;
}

/* Interrupts of the other channels must not have fired. */
static int check_other_lines_quiet(unsigned ch)
{
	for (unsigned o = 0; o < CSDMA_NUM_CH; o++)
		CHECK(o == ch || dma_irq_log[o].calls == 0,
		      "INTID %u (ch%u) fired %u times during a ch%u-only test", DMA_INTID(o), o,
		      dma_irq_log[o].calls, ch);
	return 0;
}

/* One clean single-descriptor transfer, polled: proves a channel is usable again. */
static int clean_transfer(unsigned ch, uint32_t seed)
{
	const uint32_t len = 1536;
	uint8_t *src = alloc_buf(len), *dst = alloc_dst(len);
	struct csdma_desc *d = alloc_desc(1);

	fill_pattern(src, len, seed);
	dma_desc_set(d, dma_addr(src), dma_addr(dst), len, CSDMA_DESC_F_LAST, 0);
	dma_start(ch, dma_addr(d), dma_ctrl(4, false));
	TRY(wait_status(ch, CSDMA_CH_STATUS_DONE, T_SHORT_US));
	EXPECT_CH(ch, CH_BYTES_DONE, len);
	EXPECT_CH(ch, CH_DESC_COUNT, 1);
	TRY(check_copy("recovery transfer", dst, src, len, GUARD));
	dma_write(CSDMA_IRQ_STATUS, CSDMA_IRQ_CH_ALL(ch));
	return 0;
}

static int check_reset_values(void)
{
	EXPECT(ID, CSDMA_ID_VALUE);
	EXPECT(VERSION, CSDMA_VERSION_VALUE);
	EXPECT(CAPS, CSDMA_CAPS_VALUE);
	EXPECT(SOFT_RESET, 0);
	EXPECT(IRQ_STATUS, 0);
	EXPECT(IRQ_MASK, 0);
	EXPECT(PERF_CYCLES_LO, 0);
	EXPECT(PERF_CYCLES_HI, 0);
	EXPECT(PERF_BYTES_LO, 0);
	EXPECT(PERF_BYTES_HI, 0);
	for (unsigned ch = 0; ch < CSDMA_NUM_CH; ch++) {
		EXPECT_CH(ch, CH_CTRL, 0);
		EXPECT_CH(ch, CH_STATUS, 0);
		EXPECT_CH(ch, CH_DESC_LO, 0);
		EXPECT_CH(ch, CH_DESC_HI, 0);
		EXPECT_CH(ch, CH_CUR_DESC_LO, 0);
		EXPECT_CH(ch, CH_CUR_DESC_HI, 0);
		EXPECT_CH(ch, CH_BYTES_DONE, 0);
		EXPECT_CH(ch, CH_DESC_COUNT, 0);
	}
	return 0;
}

static int check_lines_low(void)
{
	for (unsigned ch = 0; ch < CSDMA_NUM_CH; ch++)
		CHECK(!gic_pending(DMA_INTID(ch)), "ch%u interrupt line (INTID %u) is high", ch,
		      DMA_INTID(ch));
	return 0;
}

/* ------------------------------------------------------- identification */

static int t_dma_probe(unsigned ch)
{
	uint32_t id;
	uint64_t esr;
	int r;

	(void)ch;
	g_dma_present = false;
	r = dma_probe(&id, &esr);
	CHECK(r != -1, "no DMA block at 0x%08x: reading ID took a synchronous exception "
	      "(ESR=0x%08lx EC=0x%02lx DFSC=0x%02lx). Is this QEMU built with the chipsim-dma "
	      "device?", CSDMA_VIRT_BASE, esr, ESR_EC(esr), ESR_DFSC(esr));
	CHECK(r == 0, "unexpected block at 0x%08x: ID=0x%08x VERSION=0x%08x, expected ID 0x%08x "
	      "major version %u", CSDMA_VIRT_BASE, id, dma_read(CSDMA_VERSION), CSDMA_ID_VALUE,
	      CSDMA_VERSION_VALUE >> 16);
	g_dma_present = true;
	test_info("ChipSim DMA at 0x%08x, ID 0x%08x (\"CSMD\"), INTIDs %u..%u", CSDMA_VIRT_BASE,
		  id, DMA_INTID(0), DMA_INTID(CSDMA_NUM_CH - 1));
	return 0;
}

/* Section 2.1: identification registers and the CAPS fields. */
static int t_id_version_caps(unsigned ch)
{
	uint32_t caps = dma_read(CSDMA_CAPS);

	(void)ch;
	EXPECT(ID, CSDMA_ID_VALUE);
	EXPECT(VERSION, CSDMA_VERSION_VALUE);
	EXPECT(CAPS, CSDMA_CAPS_VALUE);
	CHECK_EQ("CAPS.NUM_CH", (caps & CSDMA_CAPS_NUM_CH_MASK) >> CSDMA_CAPS_NUM_CH_SHIFT,
		 CSDMA_NUM_CH);
	CHECK_EQ("CAPS.MAX_BURST", (caps & CSDMA_CAPS_MAX_BURST_MASK) >> CSDMA_CAPS_MAX_BURST_SHIFT,
		 1u << CSDMA_MAX_BURST_LOG2);
	CHECK_EQ("CAPS.ADDR_BITS", (caps & CSDMA_CAPS_ADDR_BITS_MASK) >> CSDMA_CAPS_ADDR_BITS_SHIFT,
		 CSDMA_ADDR_BITS);
	CHECK_EQ("CAPS.BUS_BYTES", (caps & CSDMA_CAPS_BUS_BYTES_MASK) >> CSDMA_CAPS_BUS_BYTES_SHIFT,
		 CSDMA_BUS_BYTES);
	test_info("VERSION %u.%u, %u channels, max burst %u beats, %u address bits, %u-byte bus",
		  dma_read(CSDMA_VERSION) >> 16, dma_read(CSDMA_VERSION) & 0xffff,
		  caps & 0xf, (caps >> 8) & 0xff, (caps >> 16) & 0xff, caps >> 24);
	return 0;
}

/*
 * Every register at its reset value (2.1, 2.2), all lines low. Run twice:
 * first on the block as the platform powered it on (nothing has written it
 * yet), then after a SOFT_RESET (the runner's setup).
 */
static int t_reset_values(unsigned ch)
{
	(void)ch;
	TRY(check_reset_values());
	TRY(check_lines_low());
	return 0;
}

/* Access types of section 2: RW masks, W1C, RO, RAZ/WI, and the ENABLE gate on START. */
static int t_register_access(unsigned ch)
{
	static const uint32_t raz[] = { 0x018, 0x01c, 0x030, 0x0fc, 0x120, 0x13c, 0x200, 0xffc };

	(void)ch;
	dma_write(CSDMA_IRQ_MASK, 0xffffffff);
	EXPECT(IRQ_MASK, CSDMA_IRQ_VALID_MASK);
	dma_write(CSDMA_IRQ_MASK, 0);
	EXPECT(IRQ_MASK, 0);
	dma_write(CSDMA_IRQ_STATUS, 0xffffffff);  /* W1C: nothing to clear, cannot set */
	EXPECT(IRQ_STATUS, 0);

	dma_write(CSDMA_ID, 0);
	dma_write(CSDMA_CAPS, 0);
	dma_write(CSDMA_PERF_BYTES_LO, 0xffffffff);
	dma_write(CSDMA_PERF_CYCLES_HI, 0xffffffff);
	EXPECT(ID, CSDMA_ID_VALUE);
	EXPECT(CAPS, CSDMA_CAPS_VALUE);
	EXPECT(PERF_BYTES_LO, 0);
	EXPECT(PERF_CYCLES_HI, 0);

	for (unsigned c = 0; c < CSDMA_NUM_CH; c++) {
		/* Every bit except START/ABORT (which would act): only the RW fields stick. */
		dma_ch_write(c, CSDMA_CH_CTRL, ~(CSDMA_CH_CTRL_START | CSDMA_CH_CTRL_ABORT));
		EXPECT_CH(c, CH_CTRL, CSDMA_CH_CTRL_RW_MASK);
		dma_ch_write(c, CSDMA_CH_CTRL, 0);
		EXPECT_CH(c, CH_CTRL, 0);
		dma_ch_write(c, CSDMA_CH_DESC_LO, 0xffffffe0);
		dma_ch_write(c, CSDMA_CH_DESC_HI, 0xffffffff);
		EXPECT_CH(c, CH_DESC_LO, 0xffffffe0);
		EXPECT_CH(c, CH_DESC_HI, CSDMA_CH_DESC_HI_MASK);
		dma_ch_write(c, CSDMA_CH_DESC_LO, 0);
		dma_ch_write(c, CSDMA_CH_DESC_HI, 0);
		for (uint32_t r = CSDMA_CH_STATUS; r <= CSDMA_CH_DESC_COUNT; r += 4)
			if (r != CSDMA_CH_DESC_LO && r != CSDMA_CH_DESC_HI)
				dma_ch_write(c, r, 0xffffffff);
		EXPECT_CH(c, CH_STATUS, 0);
		EXPECT_CH(c, CH_CUR_DESC_LO, 0);
		EXPECT_CH(c, CH_CUR_DESC_HI, 0);
		EXPECT_CH(c, CH_BYTES_DONE, 0);
		EXPECT_CH(c, CH_DESC_COUNT, 0);
	}

	for (unsigned i = 0; i < ARRAY_SIZE(raz); i++) {
		dma_write(raz[i], 0xffffffff);
		CHECK(dma_read(raz[i]) == 0, "unlisted offset 0x%03x reads 0x%08x, expected RAZ",
		      raz[i], dma_read(raz[i]));
	}

	/* START with ENABLE=0 is ignored silently (2.2). */
	uint8_t *src = alloc_buf(64), *dst = alloc_dst(64);
	struct csdma_desc *d = alloc_desc(1);

	fill_pattern(src, 64, 7);
	dma_desc_set(d, dma_addr(src), dma_addr(dst), 64, CSDMA_DESC_F_LAST, 0);
	dma_ch_write(0, CSDMA_CH_DESC_LO, (uint32_t)dma_addr(d));
	dsb(sy);
	dma_ch_write(0, CSDMA_CH_CTRL, CSDMA_CH_CTRL_START);
	udelay(200);
	EXPECT_CH(0, CH_STATUS, 0);
	EXPECT_CH(0, CH_DESC_COUNT, 0);
	EXPECT(IRQ_STATUS, 0);
	CHECK(mem_first_not(dst, POISON, 64) < 0, "START without ENABLE moved data");
	return 0;
}

/* ------------------------------------------------------- data movement */

/*
 * One descriptor, polled. The source starts 24 bytes before a 4 KiB page end
 * and the length is not a multiple of 8, so chunks split at the page boundary
 * (4.1) and the last beat is partial. BURST = channel number (1..8 beats).
 */
static int t_polled_copy(unsigned ch)
{
	const uint32_t len = 5003;
	uint8_t *src = (uint8_t *)arena_alloc(3 * 4096, 4096) + 4096 - 24;
	uint8_t *dst = (uint8_t *)arena_alloc(3 * 4096, 4096) + 40;
	struct csdma_desc *d = alloc_desc(1);

	fill_pattern(src, len, 0x1000 + ch);
	memset(dst, POISON, len + GUARD);
	dma_desc_set(d, dma_addr(src), dma_addr(dst), len, CSDMA_DESC_F_LAST, 0);
	dma_start(ch, dma_addr(d), dma_ctrl(ch, false));

	TRY(wait_status(ch, CSDMA_CH_STATUS_DONE, T_SHORT_US));
	EXPECT_CH(ch, CH_BYTES_DONE, len);
	EXPECT_CH(ch, CH_DESC_COUNT, 1);
	CHECK_EQ("CH_CUR_DESC", dma_cur_desc(ch), dma_addr(d));
	TRY(check_copy("data", dst, src, len, GUARD));
	/* DONE is recorded even though IRQ_MASK is 0; no DESC without the IRQ flag. */
	EXPECT(IRQ_STATUS, CSDMA_IRQ_DONE(ch));
	CHECK(!gic_pending(DMA_INTID(ch)), "line high with IRQ_MASK = 0");
	dma_write(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(ch));
	EXPECT(IRQ_STATUS, 0);
	return 0;
}

/* Four descriptors of different lengths, packed back to back at 8-byte alignment. */
static const uint32_t chain_lens[4] = { 256, 1000, 4096, 72 };

static int irq_chain_phase(unsigned ch, const char *phase, uint32_t flags0, uint32_t flags2,
			   bool desc_irq_all, uint32_t expect_seen)
{
	const size_t size = 8192;
	uint8_t *src = alloc_buf(size), *dst = alloc_dst(size);
	struct csdma_desc *d = alloc_desc(4);
	uint32_t off = 0, total = 0;

	fill_pattern(src, size, 0x2000 + ch);
	for (unsigned i = 0; i < 4; i++) {
		dma_desc_set(&d[i], dma_addr(src + off), dma_addr(dst + off), chain_lens[i], 0, 0);
		off += (chain_lens[i] + 7) & ~7u;
		total += chain_lens[i];
	}
	d[0].flags = flags0;
	d[2].flags = flags2;
	dma_chain_link(d, 4);

	dma_irq_log_clear();
	dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(ch));
	dma_start(ch, dma_addr(d), dma_ctrl(4, desc_irq_all));
	TRY(wait_irq(ch, CSDMA_IRQ_DONE(ch), "DONE"));
	udelay(100);  /* let any further edge arrive before counting */

	struct dma_irq_log *log = &dma_irq_log[ch];

	CHECK(log->seen == expect_seen, "%s: handler saw IRQ_STATUS bits 0x%05x, expected 0x%05x",
	      phase, log->seen, expect_seen);
	CHECK(log->empty == 0, "%s: line fired %u times with no status bit set", phase, log->empty);
	TRY(check_other_lines_quiet(ch));
	CHECK(IRQ_ST(ch) == 0, "%s: IRQ_STATUS bits 0x%05x left after the handler", phase, IRQ_ST(ch));
	CHECK(!gic_pending(DMA_INTID(ch)), "%s: line still high after W1C", phase);
	TRY(wait_status(ch, CSDMA_CH_STATUS_DONE, T_SHORT_US));
	EXPECT_CH(ch, CH_DESC_COUNT, 4);
	EXPECT_CH(ch, CH_BYTES_DONE, total);
	CHECK_EQ("CH_CUR_DESC", dma_cur_desc(ch), dma_addr(&d[3]));
	off = 0;
	for (unsigned i = 0; i < 4; i++) {
		TRY(check_copy(phase, dst + off, src + off, chain_lens[i], 0));
		off += (chain_lens[i] + 7) & ~7u;
	}
	TRY(check_copy(phase, dst + off, src + off, 0, GUARD));
	dma_write(CSDMA_IRQ_MASK, 0);
	return 0;
}

/*
 * Interrupt-driven chain (4.2 step 7/8): per-descriptor IRQ flags raise DESC,
 * the end of the chain raises DONE, and only this channel's INTID fires.
 */
static int t_irq_chain(unsigned ch)
{
	const uint32_t done = CSDMA_IRQ_DONE(ch), desc = CSDMA_IRQ_DESC(ch);

	TRY(irq_chain_phase(ch, "IRQ flag on desc 0 and 2", CSDMA_DESC_F_IRQ, CSDMA_DESC_F_IRQ,
			    false, done | desc));
	TRY(irq_chain_phase(ch, "no IRQ flags", 0, 0, false, done));
	TRY(irq_chain_phase(ch, "DESC_IRQ_ALL", 0, 0, true, done | desc));
	return 0;
}

/*
 * W1C semantics and the interrupt line equation of 2.1, watched at the GIC
 * with PSTATE.I set so the handler cannot interfere.
 */
static int t_w1c_line(unsigned ch)
{
	const unsigned intid = DMA_INTID(ch);
	const uint32_t done = CSDMA_IRQ_DONE(ch), desc = CSDMA_IRQ_DESC(ch);
	uint8_t *src = alloc_buf(512), *dst = alloc_dst(512);
	struct csdma_desc *d = alloc_desc(1);
	uint64_t daif = irq_mask_save();
	int rc = -1;

	fill_pattern(src, 512, 0x3000 + ch);
	dma_desc_set(d, dma_addr(src), dma_addr(dst), 512, CSDMA_DESC_F_LAST | CSDMA_DESC_F_IRQ, 0);
	dma_start(ch, dma_addr(d), dma_ctrl(4, false));
	if (wait_status(ch, CSDMA_CH_STATUS_DONE, T_SHORT_US))
		goto out;

#define STEP(cond, ...) do { if (!(cond)) { test_fail(__VA_ARGS__); goto out; } } while (0)
	STEP(dma_read(CSDMA_IRQ_STATUS) == (done | desc), "IRQ_STATUS = 0x%08x, expected 0x%08x",
	     dma_read(CSDMA_IRQ_STATUS), done | desc);
	STEP(!gic_pending(intid), "line high while IRQ_MASK = 0");

	dma_write(CSDMA_IRQ_MASK, desc);
	STEP(gic_pending(intid), "line low with DESC pending and unmasked");

	dma_write(CSDMA_IRQ_STATUS, done);
	STEP(dma_read(CSDMA_IRQ_STATUS) == desc, "after W1C of DONE: IRQ_STATUS = 0x%08x, expected 0x%08x",
	     dma_read(CSDMA_IRQ_STATUS), desc);
	STEP(gic_pending(intid), "line dropped although DESC is still pending and unmasked");

	dma_write(CSDMA_IRQ_STATUS, ~CSDMA_IRQ_CH_ALL(ch));  /* other channels' bits only */
	dma_write(CSDMA_IRQ_STATUS, 0);
	STEP(dma_read(CSDMA_IRQ_STATUS) == desc, "W1C of other bits changed IRQ_STATUS to 0x%08x",
	     dma_read(CSDMA_IRQ_STATUS));

	dma_write(CSDMA_IRQ_MASK, 0);
	STEP(!gic_pending(intid), "line high after IRQ_MASK cleared");
	dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(ch));
	STEP(gic_pending(intid), "line low after IRQ_MASK set again");

	dma_write(CSDMA_IRQ_STATUS, desc);
	STEP(dma_read(CSDMA_IRQ_STATUS) == 0, "IRQ_STATUS = 0x%08x after clearing everything",
	     dma_read(CSDMA_IRQ_STATUS));
	STEP(!gic_pending(intid), "line still high after the last W1C");
#undef STEP
	rc = 0;
out:
	irq_restore(daif);
	udelay(100);
	if (rc == 0) {
		CHECK(dma_irq_log[ch].calls == 0, "handler ran %u times after the line dropped",
		      dma_irq_log[ch].calls);
		TRY(check_copy("data", dst, src, 512, GUARD));
	}
	dma_write(CSDMA_IRQ_MASK, 0);
	return rc;
}

/* ------------------------------------------------------------- errors */

/*
 * Head descriptor outside RAM (no fault injection): DESC_BUSERR, ERR
 * interrupt on this channel's line, CUR_DESC left at the failing address
 * (4.2), then a clean transfer works.
 */
static int t_error_outside_ram(unsigned ch)
{
	dma_irq_log_clear();
	dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(ch));
	dma_start(ch, FAULT_ADDR, dma_ctrl(4, false));
	TRY(wait_irq(ch, CSDMA_IRQ_ERR(ch), "ERR"));
	TRY(wait_status(ch, dma_status_error(CSDMA_ERR_DESC_BUSERR), T_SHORT_US));
	CHECK(dma_irq_log[ch].seen == CSDMA_IRQ_ERR(ch), "handler saw 0x%05x, expected ERR only",
	      dma_irq_log[ch].seen);
	TRY(check_other_lines_quiet(ch));
	CHECK_EQ("CH_CUR_DESC", dma_cur_desc(ch), FAULT_ADDR);
	EXPECT_CH(ch, CH_BYTES_DONE, 0);
	EXPECT_CH(ch, CH_DESC_COUNT, 0);
	CHECK(!gic_pending(DMA_INTID(ch)), "line still high after the handler cleared ERR");

	/* Recovery: START clears ERROR and ERR_CODE (4.2 step 1). Polled, so mask the line. */
	dma_write(CSDMA_IRQ_MASK, 0);
	TRY(clean_transfer(ch, 0x4000 + ch));
	return 0;
}

enum err_case {
	EC_NEXT_OUTSIDE, EC_SRC_OUTSIDE, EC_SRC_ABOVE_40, EC_DST_OUTSIDE, EC_NEXT_MISALIGNED,
	EC_ZERO_LEN, EC_SRC_MISALIGNED, EC_DST_MISALIGNED, EC_ZERO_LEN_WINS, EC_CHAIN_LEN,
	EC_COUNT
};

static const char *const err_case_names[EC_COUNT] = {
	"next outside RAM", "src outside RAM", "src bit 40 set", "dst outside RAM",
	"next not 32-aligned", "len 0", "src not 8-aligned", "dst not 8-aligned",
	"len 0 and src misaligned", "self-linked chain",
};

/*
 * Two-descriptor chain d0 -> d1 (64 bytes each) with one thing broken.
 * Expected: the ERR_CODE, where CH_CUR_DESC stops and what was counted (4.2).
 */
static int run_err_case(enum err_case c, unsigned ch)
{
	uint8_t *src = alloc_buf(256), *dst = alloc_dst(256);
	struct csdma_desc *d = alloc_desc(2);
	uint64_t cur = dma_addr(&d[0]);
	uint32_t code, count = 0, bytes = 0;

	fill_pattern(src, 256, 0x5000 + c);
	dma_desc_set(&d[0], dma_addr(src), dma_addr(dst), 64, 0, 0);
	dma_desc_set(&d[1], dma_addr(src + 64), dma_addr(dst + 64), 64, 0, 0);
	dma_chain_link(d, 2);

	switch (c) {
	case EC_NEXT_OUTSIDE:
		d[0].next = FAULT_ADDR;
		cur = FAULT_ADDR; count = 1; bytes = 64; code = CSDMA_ERR_DESC_BUSERR;
		break;
	case EC_SRC_OUTSIDE:
		d[1].src = FAULT_ADDR;
		cur = dma_addr(&d[1]); count = 1; bytes = 64; code = CSDMA_ERR_SRC_BUSERR;
		break;
	case EC_SRC_ABOVE_40:
		d[0].src |= 1ull << CSDMA_ADDR_BITS;  /* section 3: bus error on that address */
		code = CSDMA_ERR_SRC_BUSERR;
		break;
	case EC_DST_OUTSIDE:
		d[0].dst = FAULT_ADDR;
		code = CSDMA_ERR_DST_BUSERR;
		break;
	case EC_NEXT_MISALIGNED:
		d[0].next += 16;
		cur = d[0].next; count = 1; bytes = 64; code = CSDMA_ERR_DESC_ALIGN;
		break;
	case EC_ZERO_LEN:
		d[1].len = 0;
		cur = dma_addr(&d[1]); count = 1; bytes = 64; code = CSDMA_ERR_ZERO_LEN;
		break;
	case EC_SRC_MISALIGNED:
		d[0].src += 4;
		code = CSDMA_ERR_ADDR_ALIGN;
		break;
	case EC_DST_MISALIGNED:
		d[0].dst += 2;
		code = CSDMA_ERR_ADDR_ALIGN;
		break;
	case EC_ZERO_LEN_WINS:
		d[0].len = 0;
		d[0].src += 4;
		code = CSDMA_ERR_ZERO_LEN;
		break;
	case EC_CHAIN_LEN:
	default:
		/* d0 -> d0 -> ...: the 257th fetch fails (4.2 step 2). */
		d[0].len = 8;
		d[0].flags = 0;
		d[0].next = dma_addr(&d[0]);
		count = CSDMA_MAX_CHAIN; bytes = CSDMA_MAX_CHAIN * 8; code = CSDMA_ERR_CHAIN_LEN;
		break;
	}

	dma_start(ch, dma_addr(&d[0]), dma_ctrl(4, false));
	TRY(wait_status(ch, dma_status_error(code), T_SHORT_US));
	CHECK_EQ("CH_CUR_DESC", dma_cur_desc(ch), cur);
	EXPECT_CH(ch, CH_DESC_COUNT, count);
	EXPECT_CH(ch, CH_BYTES_DONE, bytes);
	CHECK(IRQ_ST(ch) == CSDMA_IRQ_ERR(ch), "IRQ_STATUS bits 0x%05x, expected ERR only",
	      IRQ_ST(ch));
	if (bytes)  /* d0's data; the self-linked d0 copies only its 8 bytes, 256 times */
		TRY(check_copy("completed part", dst, src, MIN(d[0].len, 64u), 0));
	dma_write(CSDMA_IRQ_STATUS, CSDMA_IRQ_ERR(ch));
	TRY(clean_transfer(ch, 0x5100 + c));
	test_info("%-26s ch%u: ERR_CODE %u, CUR_DESC ok, %u desc / %u bytes counted; recovered",
		  err_case_names[c], ch, code, count, bytes);
	return 0;
}

/* Every ERR_CODE that software can provoke without fault injection, round-robin over channels. */
static int t_error_codes(unsigned ch)
{
	(void)ch;
	for (unsigned c = 0; c < EC_COUNT; c++)
		TRY(run_err_case((enum err_case)c, c % CSDMA_NUM_CH));
	return 0;
}

/* ------------------------------------------------- abort / soft reset */

#define LONG_DESCS	64
#define LONG_LEN	4096

struct long_chain {
	uint8_t *src;               /* LONG_LEN bytes, the source of every descriptor */
	uint8_t *dst;               /* LONG_DESCS * LONG_LEN, poisoned */
	struct csdma_desc *d;
};

/* A chain that takes ~2 ms of model time at BURST=0 (64 * 4 KiB in 8-byte chunks). */
static void long_chain_build(struct long_chain *lc, uint32_t seed, uint32_t flags0)
{
	lc->src = alloc_buf(LONG_LEN);
	lc->dst = alloc_dst(LONG_DESCS * LONG_LEN);
	lc->d = alloc_desc(LONG_DESCS);
	fill_pattern(lc->src, LONG_LEN, seed);
	for (unsigned i = 0; i < LONG_DESCS; i++)
		dma_desc_set(&lc->d[i], dma_addr(lc->src), dma_addr(lc->dst + i * LONG_LEN),
			     LONG_LEN, i == 0 ? flags0 : 0, 0);
	dma_chain_link(lc->d, LONG_DESCS);
}

/*
 * After an abort or reset that stopped the chain at `bytes`: blocks before
 * are complete, the interrupted block holds exactly its completed chunks,
 * and nothing after was written (4.3).
 */
static int long_chain_check_partial(const struct long_chain *lc, uint32_t bytes)
{
	uint32_t full = bytes / LONG_LEN, part = bytes % LONG_LEN;

	for (uint32_t i = 0; i < full; i++)
		TRY(check_copy("completed descriptor", lc->dst + i * LONG_LEN, lc->src, LONG_LEN, 0));
	TRY(check_copy("interrupted descriptor", lc->dst + full * LONG_LEN, lc->src, part, 0));
	long j = mem_first_not(lc->dst + bytes, POISON, (size_t)LONG_DESCS * LONG_LEN - bytes + GUARD);
	CHECK(j < 0, "byte 0x%lx of the destination was written after the stop point 0x%x",
	      (uint64_t)bytes + j, bytes);
	return 0;
}

/* Wait until DESC_COUNT >= n while BUSY; false if the channel stopped first or timed out. */
static bool wait_descs_silent(unsigned ch, uint32_t n)
{
	uint64_t d = timer_deadline_us(T_LONG_US);

	while (dma_ch_read(ch, CSDMA_CH_DESC_COUNT) < n)
		if (!(dma_ch_read(ch, CSDMA_CH_STATUS) & CSDMA_CH_STATUS_BUSY) || timer_expired(d))
			return false;
	return true;
}

static int wait_progress(unsigned ch, uint32_t min_descs)
{
	uint64_t d = timer_deadline_us(T_LONG_US);

	while (dma_ch_read(ch, CSDMA_CH_DESC_COUNT) < min_descs) {
		CHECK(dma_ch_read(ch, CSDMA_CH_STATUS) & CSDMA_CH_STATUS_BUSY,
		      "ch%u left BUSY early (CH_STATUS=0x%08x)", ch, dma_ch_read(ch, CSDMA_CH_STATUS));
		CHECK(!timer_expired(d), "ch%u made no progress (DESC_COUNT=%u)", ch,
		      dma_ch_read(ch, CSDMA_CH_DESC_COUNT));
	}
	return 0;
}

/*
 * One attempt at the busy-channel part of the abort test. Returns 1 if the
 * chain completed before the ABORT write landed (the host descheduled QEMU's
 * vCPU for longer than the chain lasts: possible without -icount, where the
 * virtual clock follows host time). That is a lost race, not a model bug.
 */
static int abort_attempt(unsigned ch, const struct long_chain *lc, uint32_t ctrl)
{
	uint32_t st, c1;

	dma_irq_log_clear();
	dma_start(ch, dma_addr(lc->d), ctrl);
	if (!wait_descs_silent(ch, 2))
		return dma_ch_read(ch, CSDMA_CH_STATUS) == CSDMA_CH_STATUS_DONE ? 1 : wait_progress(ch, 2);

	dma_ch_write(ch, CSDMA_CH_DESC_LO, (uint32_t)dma_addr(&lc->d[5]));
	c1 = dma_ch_read(ch, CSDMA_CH_DESC_COUNT);
	dma_ch_write(ch, CSDMA_CH_CTRL, ctrl | CSDMA_CH_CTRL_START);
	udelay(10);  /* about a third of a descriptor: abort mid-descriptor */

	dma_abort(ch, ctrl);
	st = dma_ch_read(ch, CSDMA_CH_STATUS);
	if (st == CSDMA_CH_STATUS_DONE && dma_ch_read(ch, CSDMA_CH_DESC_COUNT) == LONG_DESCS)
		return 1;
	EXPECT_CH(ch, CH_DESC_LO, (uint32_t)dma_addr(lc->d));
	CHECK(dma_ch_read(ch, CSDMA_CH_DESC_COUNT) >= c1,
	      "START while BUSY restarted the chain (DESC_COUNT %u -> %u)", c1,
	      dma_ch_read(ch, CSDMA_CH_DESC_COUNT));
	CHECK(st == dma_status_error(CSDMA_ERR_ABORTED),
	      "right after ABORT: CH_STATUS = 0x%08x, expected 0x%08x", st,
	      dma_status_error(CSDMA_ERR_ABORTED));
	return 0;
}

/*
 * Abort a long chain mid-flight (4.3), after checking the rules for a busy
 * channel (2.2): CH_DESC writes and a second START are ignored. Then a
 * second ABORT on the idle channel is ignored, and a clean transfer works.
 */
static int t_abort(unsigned ch)
{
	const uint32_t ctrl = dma_ctrl(0, false);
	struct long_chain lc;
	uint32_t bytes, count;
	int r = 1;

	dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(ch));
	for (unsigned attempt = 0; attempt < 4 && r == 1; attempt++) {
		if (attempt)
			test_info("chain completed before ABORT landed (host delay); retrying");
		arena_reset();
		long_chain_build(&lc, 0x6000 + ch, 0);
		r = abort_attempt(ch, &lc, ctrl);
		TRY(r < 0 ? -1 : 0);
	}
	CHECK(r == 0, "chain always completed before ABORT: run QEMU with -icount");
	TRY(wait_irq(ch, CSDMA_IRQ_ERR(ch), "ERR"));
	CHECK(dma_irq_log[ch].seen == CSDMA_IRQ_ERR(ch), "handler saw 0x%05x, expected ERR only",
	      dma_irq_log[ch].seen);

	bytes = dma_ch_read(ch, CSDMA_CH_BYTES_DONE);
	count = dma_ch_read(ch, CSDMA_CH_DESC_COUNT);
	CHECK(bytes % 8 == 0, "BYTES_DONE %u is not a whole number of 8-byte chunks (BURST=0)", bytes);
	CHECK(count == bytes / LONG_LEN, "DESC_COUNT %u inconsistent with BYTES_DONE %u", count, bytes);
	CHECK(count < LONG_DESCS, "abort came after the chain had finished");
	CHECK_EQ("CH_CUR_DESC", dma_cur_desc(ch), dma_addr(&lc.d[count]));
	udelay(500);  /* nothing may move after the abort */
	CHECK(dma_ch_read(ch, CSDMA_CH_BYTES_DONE) == bytes, "BYTES_DONE moved after ABORT");
	TRY(long_chain_check_partial(&lc, bytes));
	test_info("aborted after %u descriptors + %u bytes (%u of %u bytes)", count,
		  bytes % LONG_LEN, bytes, LONG_DESCS * LONG_LEN);

	/* ABORT on an idle channel: ignored, nothing raised. */
	dma_irq_log_clear();
	dma_abort(ch, ctrl);
	udelay(100);
	EXPECT_CH(ch, CH_STATUS, dma_status_error(CSDMA_ERR_ABORTED));
	CHECK(dma_irq_log[ch].calls == 0 && IRQ_ST(ch) == 0, "ABORT while idle raised an interrupt");

	TRY(clean_transfer(ch, 0x6100 + ch));
	dma_write(CSDMA_IRQ_MASK, 0);
	return 0;
}

/*
 * SOFT_RESET with all four channels busy and their lines high (6): every
 * channel stops at once, every register returns to reset, lines go low, and
 * nothing moves afterwards. Then every channel works again.
 */
static int t_soft_reset(unsigned ch)
{
	struct long_chain lc[CSDMA_NUM_CH];
	bool busy[CSDMA_NUM_CH];
	uint32_t bytes[CSDMA_NUM_CH];
	unsigned nbusy = 0;
	uint64_t daif;
	int rc = 0;

	(void)ch;
	/* Retry only if the host stalled QEMU so long that every chain finished (no -icount). */
	for (unsigned attempt = 0; attempt < 4 && nbusy == 0; attempt++) {
		dma_test_setup();
		for (unsigned c = 0; c < CSDMA_NUM_CH; c++)
			long_chain_build(&lc[c], 0x7000 + c, CSDMA_DESC_F_IRQ);

		daif = irq_mask_save();
		dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
		for (unsigned c = 0; c < CSDMA_NUM_CH; c++)
			dma_start(c, dma_addr(lc[c].d), dma_ctrl(0, false));
		/* Descriptor 0 of each chain (IRQ flag) is done well within 200 us. */
		wait_descs_silent(0, 1);
		udelay(200);
		nbusy = 0;
		for (unsigned c = 0; c < CSDMA_NUM_CH; c++) {
			busy[c] = dma_ch_read(c, CSDMA_CH_STATUS) & CSDMA_CH_STATUS_BUSY;
			bytes[c] = dma_ch_read(c, CSDMA_CH_BYTES_DONE);
			nbusy += busy[c];
			if (!gic_pending(DMA_INTID(c)) && rc == 0) {
				test_fail("before reset: ch%u line low (CH_STATUS=0x%08x IRQ_STATUS=0x%08x), "
					  "expected DESC raised", c, dma_ch_read(c, CSDMA_CH_STATUS),
					  dma_read(CSDMA_IRQ_STATUS));
				rc = -1;
			}
		}

		dma_write(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
		if (rc == 0)
			rc = check_reset_values();
		if (rc == 0)
			rc = check_lines_low();
		irq_restore(daif);
		TRY(rc);
		if (nbusy == 0)
			test_info("all chains finished before the reset (host delay); retrying");
	}
	CHECK(nbusy > 0, "no channel still busy at SOFT_RESET: run QEMU with -icount");

	/* Nothing moves after the reset: the far end of each interrupted chain stays poisoned. */
	udelay(3000);  /* longer than a whole chain */
	for (unsigned c = 0; c < CSDMA_NUM_CH; c++) {
		const uint32_t tail = LONG_LEN * (LONG_DESCS / 2);

		EXPECT_CH(c, CH_BYTES_DONE, 0);
		if (busy[c] && bytes[c] < tail / 2)
			CHECK(mem_first_not(lc[c].dst + tail, POISON, tail + GUARD) < 0,
			      "ch%u: the second half of the destination was written after SOFT_RESET", c);
	}
	test_info("%u of 4 channels busy at SOFT_RESET", nbusy);
	CHECK(dma_irq_log[0].calls + dma_irq_log[1].calls + dma_irq_log[2].calls +
	      dma_irq_log[3].calls == 0, "an interrupt fired after the reset");

	for (unsigned c = 0; c < CSDMA_NUM_CH; c++)
		TRY(clean_transfer(c, 0x7100 + c));
	return 0;
}

/* ------------------------------------------- concurrency / perf counters */

/*
 * All four channels at once on disjoint buffers and descriptors (4.4), each
 * completing through its own interrupt line.
 */
static int t_concurrent(unsigned ch)
{
	enum { NDESC = 6 };
	uint8_t *src[CSDMA_NUM_CH], *dst[CSDMA_NUM_CH];
	struct csdma_desc *d[CSDMA_NUM_CH];
	uint32_t total[CSDMA_NUM_CH], size[CSDMA_NUM_CH];
	uint64_t all = 0, ref_cycles = 0, cycles;

	(void)ch;
	for (unsigned c = 0; c < CSDMA_NUM_CH; c++) {
		uint32_t off = 0;

		size[c] = 0;
		for (unsigned i = 0; i < NDESC; i++)
			size[c] += (1024 + 512 * c + 8 * i + 7) & ~7u;
		src[c] = alloc_buf(size[c]);
		dst[c] = alloc_dst(size[c]);
		d[c] = alloc_desc(NDESC);
		fill_pattern(src[c], size[c], 0x8000 + c);
		total[c] = 0;
		for (unsigned i = 0; i < NDESC; i++) {
			uint32_t len = 1024 + 512 * c + 8 * i - c;  /* ch1..3: odd tails */

			dma_desc_set(&d[c][i], dma_addr(src[c] + off), dma_addr(dst[c] + off), len, 0, 0);
			off += (len + 7) & ~7u;
			total[c] += len;
		}
		dma_chain_link(d[c], NDESC);
		all += total[c];
		ref_cycles += dma_ref_chain_cycles(d[c], NDESC, 4);
	}

	dma_irq_log_clear();
	dma_write(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
	for (unsigned c = 0; c < CSDMA_NUM_CH; c++)
		dma_start(c, dma_addr(d[c]), dma_ctrl(4, false));
	for (unsigned c = 0; c < CSDMA_NUM_CH; c++)
		TRY(wait_irq(c, CSDMA_IRQ_DONE(c), "DONE"));

	for (unsigned c = 0; c < CSDMA_NUM_CH; c++) {
		uint32_t off = 0;

		CHECK(dma_irq_log[c].seen == CSDMA_IRQ_DONE(c) && dma_irq_log[c].empty == 0,
		      "ch%u handler saw 0x%05x (%u empty calls), expected DONE only", c,
		      dma_irq_log[c].seen, dma_irq_log[c].empty);
		TRY(wait_status(c, CSDMA_CH_STATUS_DONE, T_SHORT_US));
		EXPECT_CH(c, CH_DESC_COUNT, NDESC);
		EXPECT_CH(c, CH_BYTES_DONE, total[c]);
		for (unsigned i = 0; i < NDESC; i++) {
			TRY(check_copy("concurrent", dst[c] + off, src[c] + off, d[c][i].len, 0));
			off += (d[c][i].len + 7) & ~7u;
		}
	}
	CHECK_EQ("PERF_BYTES", dma_perf_bytes(), all);
	cycles = dma_perf_cycles();
	/* Section 7: busy time of every channel is summed; contention can only add to it. */
	CHECK(cycles >= ref_cycles, "PERF_CYCLES %lu below the no-contention sum %lu", cycles,
	      ref_cycles);
	test_info("4 channels, %lu bytes; PERF_CYCLES %lu, no-contention reference sum %lu", all,
		  cycles, ref_cycles);
	dma_write(CSDMA_IRQ_MASK, 0);
	return 0;
}

/*
 * Performance counters (7) against the reference timing (5.1). With one
 * channel busy every model must match the reference exactly, so the checks
 * are equalities.
 */
static int run_perf_step(const char *what, unsigned ch, const struct csdma_desc *d, uint32_t ctrl, uint32_t expect_status, uint64_t expect_cycles,
			 uint64_t expect_bytes)
{
	uint64_t c0 = dma_perf_cycles(), b0 = dma_perf_bytes(), dc, db;

	dma_start(ch, dma_addr(d), ctrl);
	TRY(wait_status(ch, expect_status, T_SHORT_US));
	dc = dma_perf_cycles() - c0;
	db = dma_perf_bytes() - b0;
	CHECK(db == expect_bytes, "%s: PERF_BYTES grew by %lu, expected %lu", what, db, expect_bytes);
	CHECK(dc == expect_cycles, "%s: PERF_CYCLES grew by %lu, reference timing says %lu", what,
	      dc, expect_cycles);
	if (!(expect_status & CSDMA_CH_STATUS_ERROR))
		EXPECT_CH(ch, CH_BYTES_DONE, (uint32_t)expect_bytes);
	test_info("%-28s %5lu bytes %6lu cycles (reference %lu)", what, db, dc, expect_cycles);
	dma_write(CSDMA_IRQ_STATUS, CSDMA_IRQ_CH_ALL(ch));
	return 0;
}

static int t_perf_counters(unsigned ch)
{
	uint8_t *srcpage = arena_alloc(4 * 4096, 4096), *dstpage = arena_alloc(4 * 4096, 4096);
	uint8_t *src = srcpage + 4096 - 40, *dst = dstpage + 16;
	struct csdma_desc *one = alloc_desc(1), *three = alloc_desc(3), *bad = alloc_desc(1);
	const uint32_t len = 3000;
	uint64_t ref;

	(void)ch;
	ch = 0;
	EXPECT(PERF_BYTES_LO, 0);
	EXPECT(PERF_CYCLES_LO, 0);
	fill_pattern(srcpage, 4 * 4096, 0x9000);

	dma_desc_set(one, dma_addr(src), dma_addr(dst), len, CSDMA_DESC_F_LAST, 0);
	ref = dma_ref_desc_cycles(one->src, one->dst, len, 4);
	TRY(run_perf_step("1 desc, BURST=4", ch, one, dma_ctrl(4, false),
			  CSDMA_CH_STATUS_DONE, ref, len));
	TRY(run_perf_step("same, BURST=7 (acts as 4)", ch, one, dma_ctrl(7, false),
			  CSDMA_CH_STATUS_DONE, ref, len));
	TRY(run_perf_step("same, BURST=0", ch, one, dma_ctrl(0, false), CSDMA_CH_STATUS_DONE,
			  dma_ref_desc_cycles(one->src, one->dst, len, 0), len));

	dma_desc_set(&three[0], dma_addr(srcpage), dma_addr(dstpage + 8192), 100, 0, 0);
	dma_desc_set(&three[1], dma_addr(srcpage + 104), dma_addr(dstpage + 8192 + 104), 4096, 0, 0);
	dma_desc_set(&three[2], dma_addr(srcpage + 4200), dma_addr(dstpage + 8192 + 4200), 8, 0, 0);
	dma_chain_link(three, 3);
	TRY(run_perf_step("3-desc chain, BURST=1", ch, three, dma_ctrl(1, false),
			  CSDMA_CH_STATUS_DONE, dma_ref_chain_cycles(three, 3, 1), 100 + 4096 + 8));

	/* ZERO_LEN is detected at the end of decode: fetch + decode cycles, no bytes (5.1). */
	dma_desc_set(bad, dma_addr(src), dma_addr(dst), 0, CSDMA_DESC_F_LAST, 0);
	TRY(run_perf_step("ZERO_LEN error", ch, bad, dma_ctrl(4, false),
			  dma_status_error(CSDMA_ERR_ZERO_LEN),
			  CSDMA_LAT_RD_DEFAULT + CSDMA_FETCH_BEATS + CSDMA_T_DEC, 0));

	TRY(check_copy("data", dst, src, len, 0));
	dma_soft_reset();
	EXPECT(PERF_BYTES_LO, 0);
	EXPECT(PERF_CYCLES_LO, 0);
	return 0;
}

const struct test_case dma_tests[] = {
	{ .name = "dma_probe", .fn = t_dma_probe },
	{ .name = "power_on_values", .fn = t_reset_values, .needs_dma = true, .no_setup = true },
	{ .name = "id_version_caps", .fn = t_id_version_caps, .needs_dma = true },
	{ .name = "reset_values", .fn = t_reset_values, .needs_dma = true },
	{ .name = "register_access", .fn = t_register_access, .needs_dma = true },
	{ .name = "polled_copy", .fn = t_polled_copy, .per_channel = true, .needs_dma = true },
	{ .name = "irq_chain", .fn = t_irq_chain, .per_channel = true, .needs_dma = true },
	{ .name = "w1c_line", .fn = t_w1c_line, .per_channel = true, .needs_dma = true },
	{ .name = "error_outside_ram", .fn = t_error_outside_ram, .per_channel = true, .needs_dma = true },
	{ .name = "error_codes", .fn = t_error_codes, .needs_dma = true },
	{ .name = "abort", .fn = t_abort, .per_channel = true, .needs_dma = true },
	{ .name = "soft_reset", .fn = t_soft_reset, .needs_dma = true },
	{ .name = "concurrent_4ch", .fn = t_concurrent, .needs_dma = true },
	{ .name = "perf_counters", .fn = t_perf_counters, .needs_dma = true },
};
const unsigned dma_tests_count = ARRAY_SIZE(dma_tests);

/* --------------------------------------------- fault-injection recovery */

/*
 * Meant for QEMU's fault-injection properties (spec 9). A driver-style
 * recovery loop: on a bus error the chain is resumed from CH_CUR_DESC (the
 * failing descriptor; earlier ones are complete, and re-copying the failing
 * one is idempotent). Passes when every transfer ends with correct data and
 * every error seen is a bus error.
 */
static int t_fault_recovery(unsigned ch)
{
	enum { TRANSFERS = 64, NDESC = 8, DLEN = 512, MAX_RESTARTS = 20000 };
	unsigned faults[4] = { 0 }, restarts = 0;

	for (unsigned t = 0; t < TRANSFERS; t++) {
		uint8_t *src = alloc_buf(NDESC * DLEN), *dst = alloc_dst(NDESC * DLEN);
		struct csdma_desc *d = alloc_desc(NDESC);
		uint64_t head = dma_addr(d);
		uint32_t st;

		ch = t % CSDMA_NUM_CH;
		fill_pattern(src, NDESC * DLEN, 0xa000 + t);
		for (unsigned i = 0; i < NDESC; i++)
			dma_desc_set(&d[i], dma_addr(src + i * DLEN), dma_addr(dst + i * DLEN), DLEN, 0, 0);
		dma_chain_link(d, NDESC);

		for (;;) {
			dma_start(ch, head, dma_ctrl(4, false));
			CHECK(dma_wait_idle(ch, T_SHORT_US, &st) == 0, "transfer %u: timeout", t);
			if (st == CSDMA_CH_STATUS_DONE)
				break;
			uint32_t code = dma_err_code(st);

			CHECK(code >= CSDMA_ERR_DESC_BUSERR && code <= CSDMA_ERR_DST_BUSERR,
			      "transfer %u: CH_STATUS 0x%08x is not a bus error", t, st);
			faults[code]++;
			head = dma_cur_desc(ch);
			CHECK(head >= dma_addr(d) && head < dma_addr(d + NDESC),
			      "transfer %u: CUR_DESC 0x%lx outside the chain", t, head);
			CHECK(++restarts < MAX_RESTARTS, "giving up after %u restarts", restarts);
		}
		dma_write(CSDMA_IRQ_STATUS, CSDMA_IRQ_CH_ALL(ch));
		TRY(check_copy("recovered transfer", dst, src, NDESC * DLEN, GUARD));
		arena_reset();
	}
	test_info("FAULT-RECOVERY: %u transfers ok; faults recovered: desc %u, src %u, dst %u",
		  TRANSFERS, faults[1], faults[2], faults[3]);
	if (!(faults[1] + faults[2] + faults[3]))
		test_info("note: no faults seen; fault injection looks off");
	return 0;
}

const struct test_case dma_fault_tests[] = {
	{ .name = "dma_probe", .fn = t_dma_probe },
	{ .name = "fault_recovery", .fn = t_fault_recovery, .needs_dma = true },
};
const unsigned dma_fault_tests_count = ARRAY_SIZE(dma_fault_tests);
