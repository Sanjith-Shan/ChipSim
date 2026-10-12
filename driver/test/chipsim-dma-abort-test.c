// SPDX-License-Identifier: GPL-2.0
/*
 * Abort test for the chipsim-dma dmaengine driver (ChipSim virtual platform).
 *
 * dmatest never terminates a transfer the hardware is still copying. This
 * module does, once per channel, through the public dmaengine API only:
 *
 *  1. Submit one 4 MiB DMA_MEMCPY. With 16-beat (128-byte) chunks of
 *     LAT_RD + LAT_WR + 2 * 16 = 36 cycles each, it takes 32768 * 36 cycles
 *     = 11.8 ms of guest time (REGISTERS.md 5.1), far longer than the test
 *     needs to catch it mid-flight.
 *  2. Poll tx_status until the residue drops below len (copying has begun);
 *     that residue must satisfy 0 < residue < len.
 *  3. dmaengine_terminate_sync() while it runs.
 *  4. The completion callback must not report success (with virt-dma it is
 *     not called at all), and tx_status must not say DMA_COMPLETE.
 *  5. Destination: src and dst are page aligned, so every chunk boundary is a
 *     multiple of 128 bytes. dst is prefilled with ~src, so the first byte
 *     that differs from src locates the abort boundary D = round_down(i, 128)
 *     (spec 4.3: chunks before the abort are written; the in-flight chunk
 *     [D, D + 128) is undefined and not checked; everything after it must be
 *     untouched). Checks: 0 < D < len, D >= len - residue (no progress lost),
 *     dst[0, D) == src, dst[D + 128, len) == ~src.
 *  6. The channel then completes a fresh 1 MiB memcpy with correct data, so
 *     no stale error or IRQ_STATUS bit survived the abort.
 *
 * The driver's debugfs counters (aborts, transfers) and IRQ_STATUS are
 * checked from user space by scripts/run_dmatest.sh. One line per channel:
 *   chipsim-dma-abort-test: <chan>: PASS|FAIL ...
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/gfp.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "chipsim_dma_regs.h"

#define ABORT_LEN	SZ_4M
#define FRESH_LEN	SZ_1M
/* Largest chunk: BURST = 4 (the driver programs CAPS.MAX_BURST) -> 16 beats. */
#define CHUNK_MAX	(CSDMA_BUS_BYTES << CSDMA_MAX_BURST_LOG2)
#define START_POLL_US	100000

static_assert(ABORT_LEN <= (PAGE_SIZE << MAX_PAGE_ORDER));

struct abort_ctx {
	struct completion done;
	bool called;
	enum dmaengine_tx_result result;
};

static void abort_test_cb(void *param, const struct dmaengine_result *res)
{
	struct abort_ctx *ctx = param;

	ctx->called = true;
	ctx->result = res ? res->result : DMA_TRANS_NOERROR;
	complete(&ctx->done);
}

static bool chipsim_filter(struct dma_chan *chan, void *param)
{
	struct device *dev = chan->device->dev;

	return dev->driver && !strcmp(dev->driver->name, "chipsim-dma") &&
	       chan->chan_id == (uintptr_t)param;
}

static u8 pattern(size_t i, unsigned int ch)
{
	return (u8)(i * 31 + (i >> 9) + ch * 17 + 1);
}

/* Submit dst <- src (len bytes); returns the cookie or a negative errno. */
static dma_cookie_t submit(struct dma_chan *chan, dma_addr_t dst, dma_addr_t src,
			   size_t len, struct abort_ctx *ctx)
{
	struct dma_async_tx_descriptor *tx;

	tx = dmaengine_prep_dma_memcpy(chan, dst, src, len, DMA_PREP_INTERRUPT);
	if (!tx)
		return -EIO;
	init_completion(&ctx->done);
	ctx->called = false;
	tx->callback_result = abort_test_cb;
	tx->callback_param = ctx;
	return dmaengine_submit(tx);
}

/* Returns 0 on PASS; on FAIL fills @why. Logs the result line itself. */
static int test_channel(unsigned int ch)
{
	unsigned int order = get_order(ABORT_LEN);
	struct dma_tx_state state = { };
	struct abort_ctx ctx = { };
	dma_addr_t src_dma = DMA_MAPPING_ERROR, dst_dma = DMA_MAPPING_ERROR;
	struct page *src_pg = NULL, *dst_pg = NULL;
	enum dma_status status = DMA_ERROR;
	char why[160] = "";
	struct dma_chan *chan;
	struct device *dev;
	dma_cap_mask_t mask;
	dma_cookie_t cookie;
	size_t i, d = 0;
	u32 residue = 0;
	u8 *src, *dst;
	int waited;

	dma_cap_zero(mask);
	dma_cap_set(DMA_MEMCPY, mask);
	chan = dma_request_channel(mask, chipsim_filter, (void *)(uintptr_t)ch);
	if (!chan) {
		pr_info("ch%u: FAIL cannot request channel\n", ch);
		return -ENODEV;
	}
	dev = chan->device->dev;

	src_pg = alloc_pages(GFP_KERNEL, order);
	dst_pg = alloc_pages(GFP_KERNEL, order);
	if (!src_pg || !dst_pg) {
		snprintf(why, sizeof(why), "cannot allocate 2 x %u bytes", ABORT_LEN);
		goto out;
	}
	src = page_address(src_pg);
	dst = page_address(dst_pg);
	for (i = 0; i < ABORT_LEN; i++) {
		src[i] = pattern(i, ch);
		dst[i] = ~src[i];
	}

	src_dma = dma_map_page(dev, src_pg, 0, ABORT_LEN, DMA_TO_DEVICE);
	dst_dma = dma_map_page(dev, dst_pg, 0, ABORT_LEN, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dev, src_dma) || dma_mapping_error(dev, dst_dma)) {
		snprintf(why, sizeof(why), "dma_map_page failed");
		goto out;
	}

	/* 1-3: start a long copy, wait until it is moving, terminate it. */
	cookie = submit(chan, dst_dma, src_dma, ABORT_LEN, &ctx);
	if (cookie < 0) {
		snprintf(why, sizeof(why), "prep/submit failed (%d)", cookie);
		goto out;
	}
	dma_async_issue_pending(chan);
	for (waited = 0; waited < START_POLL_US; waited += 2) {
		status = dmaengine_tx_status(chan, cookie, &state);
		residue = state.residue;
		if (status != DMA_IN_PROGRESS || residue < ABORT_LEN)
			break;
		udelay(2);
	}
	dmaengine_terminate_sync(chan);

	if (status != DMA_IN_PROGRESS || residue == 0 || residue >= ABORT_LEN) {
		snprintf(why, sizeof(why),
			 "not caught mid-flight: status %d residue %u after %d us",
			 status, residue, waited);
		goto out;
	}

	/* 4: no success reported, cookie not complete. */
	if (ctx.called && ctx.result == DMA_TRANS_NOERROR) {
		snprintf(why, sizeof(why), "callback reported success for the aborted copy");
		goto out;
	}
	status = dmaengine_tx_status(chan, cookie, NULL);
	if (status == DMA_COMPLETE) {
		snprintf(why, sizeof(why), "tx_status says DMA_COMPLETE after abort");
		goto out;
	}

	/* 5: destination contents around the abort boundary. */
	dma_sync_single_for_cpu(dev, dst_dma, ABORT_LEN, DMA_BIDIRECTIONAL);
	for (i = 0; i < ABORT_LEN && dst[i] == src[i]; i++)
		;
	d = round_down(i, CHUNK_MAX);
	if (d == 0 || i == ABORT_LEN) {
		snprintf(why, sizeof(why), "abort boundary %zu not inside (0, %u)", i,
			 ABORT_LEN);
		goto out;
	}
	if (d < ABORT_LEN - residue) {
		snprintf(why, sizeof(why),
			 "boundary %zu below progress %u seen before the abort: bytes lost",
			 d, ABORT_LEN - residue);
		goto out;
	}
	for (i = d + CHUNK_MAX; i < ABORT_LEN; i++) {
		if (dst[i] != (u8)~src[i]) {
			snprintf(why, sizeof(why),
				 "byte %zu beyond the in-flight chunk [%zu, %zu) was written",
				 i, d, d + CHUNK_MAX);
			goto out;
		}
	}

	/* 6: the channel still works: fresh copy into a cleared buffer. */
	memset(dst, 0, FRESH_LEN);
	dma_sync_single_for_device(dev, dst_dma, ABORT_LEN, DMA_BIDIRECTIONAL);
	cookie = submit(chan, dst_dma, src_dma, FRESH_LEN, &ctx);
	if (cookie < 0) {
		snprintf(why, sizeof(why), "fresh copy: prep/submit failed (%d)", cookie);
		goto out;
	}
	dma_async_issue_pending(chan);
	if (!wait_for_completion_timeout(&ctx.done, msecs_to_jiffies(2000))) {
		dmaengine_terminate_sync(chan);
		snprintf(why, sizeof(why), "fresh copy: no completion in 2 s");
		goto out;
	}
	if (ctx.result != DMA_TRANS_NOERROR ||
	    dmaengine_tx_status(chan, cookie, NULL) != DMA_COMPLETE) {
		snprintf(why, sizeof(why), "fresh copy: completed with result %d",
			 ctx.result);
		goto out;
	}
	dma_sync_single_for_cpu(dev, dst_dma, ABORT_LEN, DMA_BIDIRECTIONAL);
	if (memcmp(dst, src, FRESH_LEN)) {
		snprintf(why, sizeof(why), "fresh copy: data mismatch");
		goto out;
	}

out:
	if (!dma_mapping_error(dev, dst_dma))
		dma_unmap_page(dev, dst_dma, ABORT_LEN, DMA_BIDIRECTIONAL);
	if (!dma_mapping_error(dev, src_dma))
		dma_unmap_page(dev, src_dma, ABORT_LEN, DMA_TO_DEVICE);
	if (src_pg)
		__free_pages(src_pg, order);
	if (dst_pg)
		__free_pages(dst_pg, order);

	if (why[0])
		pr_info("%s: FAIL %s\n", dma_chan_name(chan), why);
	else
		pr_info("%s: PASS aborted at %zu of %u bytes (residue %u before terminate), fresh %u-byte copy ok\n",
			dma_chan_name(chan), d, ABORT_LEN, residue, FRESH_LEN);
	dma_release_channel(chan);
	return why[0] ? -EIO : 0;
}

static int __init abort_test_init(void)
{
	unsigned int ch, passed = 0;

	for (ch = 0; ch < CSDMA_NUM_CH; ch++)
		passed += test_channel(ch) == 0;
	pr_info("done: %u of %u channels passed\n", passed, CSDMA_NUM_CH);
	return 0;
}
module_init(abort_test_init);

static void __exit abort_test_exit(void)
{
}
module_exit(abort_test_exit);

MODULE_DESCRIPTION("chipsim-dma: terminate a running memcpy, check the aftermath");
MODULE_LICENSE("GPL");
