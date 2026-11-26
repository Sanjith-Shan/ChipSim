// SPDX-License-Identifier: GPL-2.0
/*
 * Abort test for the chipsim-dma dmaengine driver (ChipSim virtual platform).
 *
 * dmatest never terminates a transfer the hardware is still copying. This
 * module does, per channel, through the public dmaengine API only:
 *
 *  1. Submit one long DMA_MEMCPY. With 16-beat (128-byte) chunks of
 *     LAT_RD + LAT_WR + 2 * 16 = 36 cycles each (REGISTERS.md 5.1), 8 MiB
 *     takes 23.6 ms and 12 MiB 35.4 ms of guest time.
 *  2. Poll tx_status until the residue drops below len (copying has begun);
 *     that residue must satisfy 0 < residue < len.
 *  3. dmaengine_terminate_sync() while it runs.
 *  4. The completion callback must not report success (with virt-dma it is
 *     not called at all), and tx_status must not say DMA_COMPLETE.
 *  5. Destination: both buffers are page aligned, so every chunk boundary is a
 *     multiple of 128 bytes. dst is prefilled with ~src, so the first byte
 *     that differs from src locates the abort boundary D = round_down(i, 128)
 *     (spec 4.3: chunks before the abort are written; the in-flight chunk
 *     [D, D + 128) is undefined and not checked; everything after it must be
 *     untouched). Checks: 0 < D < len, D >= len - residue (no progress lost),
 *     dst[0, D) == src, dst[D + 128, len) == ~src.
 *  6. The channel then completes a fresh 1 MiB memcpy with correct data, so
 *     no stale error or IRQ_STATUS bit survived the abort.
 *
 * Without -icount, QEMU's guest clock keeps running while the vCPU thread is
 * descheduled, so on a loaded host the whole copy can finish before the test
 * gets to look at it. Such an attempt (copy complete at the first poll, or
 * finished before the ABORT write landed, which spec 4.4 then ignores) proves
 * nothing either way: it is INCONCLUSIVE and retried with a longer copy,
 * 8 MiB then 12 MiB, up to ABORT_ATTEMPTS attempts. 12 MiB is the cap: the
 * buffers are dma_alloc_coherent() (physically contiguous, so CMA, 32 MiB in
 * the ChipSim kernels), and two 16 MiB buffers would need all of it. Still
 * inconclusive after the last attempt is a FAIL saying so.
 *
 * The driver's debugfs counters and IRQ_STATUS are checked from user space by
 * scripts/run_dmatest.sh. One line per channel:
 *   chipsim_dma_abort_test: <chan>: PASS ... attempts=<n> inconclusive=<m> ...
 *   chipsim_dma_abort_test: <chan>: FAIL <why> attempts=<n> inconclusive=<m>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include "chipsim_dma_regs.h"

#define ABORT_LEN_FIRST	SZ_8M
#define ABORT_LEN_CAP	(12 * SZ_1M)
#define ABORT_ATTEMPTS	4
#define FRESH_LEN	SZ_1M
/* Largest chunk: BURST = 4 (the driver programs CAPS.MAX_BURST) -> 16 beats. */
#define CHUNK_MAX	(CSDMA_BUS_BYTES << CSDMA_MAX_BURST_LOG2)
#define START_POLL_US	100000

enum attempt_result { ATTEMPT_PASS, ATTEMPT_INCONCLUSIVE, ATTEMPT_FAIL };

struct abort_ctx {
	struct completion done;
	bool called;
	enum dmaengine_tx_result result;
};

struct abort_bufs {
	struct device *dev;
	u8 *src, *dst;
	dma_addr_t src_dma, dst_dma;
	size_t size;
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
static dma_cookie_t submit(struct dma_chan *chan, struct abort_bufs *b, size_t len,
			   struct abort_ctx *ctx)
{
	struct dma_async_tx_descriptor *tx;

	tx = dmaengine_prep_dma_memcpy(chan, b->dst_dma, b->src_dma, len,
				       DMA_PREP_INTERRUPT);
	if (!tx)
		return -EIO;
	init_completion(&ctx->done);
	ctx->called = false;
	tx->callback_result = abort_test_cb;
	tx->callback_param = ctx;
	return dmaengine_submit(tx);
}

/* Coherent, physically contiguous buffers: the largest size up to the cap that fits. */
static int alloc_bufs(struct abort_bufs *b, struct device *dev)
{
	size_t size;

	b->dev = dev;
	for (size = ABORT_LEN_CAP; size >= SZ_4M; size -= SZ_4M) {
		b->src = dma_alloc_coherent(dev, size, &b->src_dma, GFP_KERNEL);
		b->dst = b->src ? dma_alloc_coherent(dev, size, &b->dst_dma, GFP_KERNEL) : NULL;
		if (b->dst) {
			b->size = size;
			return 0;
		}
		if (b->src)
			dma_free_coherent(dev, size, b->src, b->src_dma);
	}
	return -ENOMEM;
}

static void free_bufs(struct abort_bufs *b)
{
	dma_free_coherent(b->dev, b->size, b->dst, b->dst_dma);
	dma_free_coherent(b->dev, b->size, b->src, b->src_dma);
}

/* One abort attempt of @len bytes. On PASS sets *@boundary and *@residue. */
static enum attempt_result abort_once(struct dma_chan *chan, unsigned int ch,
				      struct abort_bufs *b, size_t len, size_t *boundary,
				      u32 *residue, char *why, size_t whylen)
{
	enum dma_status status = DMA_ERROR;
	struct dma_tx_state state = { };
	struct abort_ctx ctx = { };
	dma_cookie_t cookie;
	size_t i, d;
	int waited;

	for (i = 0; i < len; i++) {
		b->src[i] = pattern(i, ch);
		b->dst[i] = ~b->src[i];
	}

	/* 1-3: start the copy, wait until it is moving, terminate it. */
	cookie = submit(chan, b, len, &ctx);
	if (cookie < 0) {
		snprintf(why, whylen, "prep/submit failed (%d)", cookie);
		return ATTEMPT_FAIL;
	}
	dma_async_issue_pending(chan);
	for (waited = 0; waited < START_POLL_US; waited += 2) {
		status = dmaengine_tx_status(chan, cookie, &state);
		if (status != DMA_IN_PROGRESS || state.residue < len)
			break;
		udelay(2);
	}
	*residue = state.residue;
	dmaengine_terminate_sync(chan);

	if (status == DMA_COMPLETE ||
	    (status == DMA_IN_PROGRESS && *residue == 0))
		return ATTEMPT_INCONCLUSIVE;	/* finished before the first look */
	if (status != DMA_IN_PROGRESS || *residue >= len) {
		snprintf(why, whylen, "copy never started: status %d residue %u after %d us",
			 status, *residue, waited);
		return ATTEMPT_FAIL;
	}

	/* 5 first: the data tell whether the ABORT landed before the end. */
	for (i = 0; i < len && b->dst[i] == b->src[i]; i++)
		;
	if (i == len)
		return ATTEMPT_INCONCLUSIVE;	/* chain finished first; ABORT ignored */

	/* 4: no success reported, cookie not complete. */
	if (ctx.called && ctx.result == DMA_TRANS_NOERROR) {
		snprintf(why, whylen, "callback reported success for the aborted copy");
		return ATTEMPT_FAIL;
	}
	if (dmaengine_tx_status(chan, cookie, NULL) == DMA_COMPLETE) {
		snprintf(why, whylen, "tx_status says DMA_COMPLETE after abort");
		return ATTEMPT_FAIL;
	}

	d = round_down(i, CHUNK_MAX);
	if (d == 0) {
		snprintf(why, whylen, "abort boundary %zu: nothing copied", i);
		return ATTEMPT_FAIL;
	}
	if (d < len - *residue) {
		snprintf(why, whylen,
			 "boundary %zu below progress %zu seen before the abort: bytes lost",
			 d, len - *residue);
		return ATTEMPT_FAIL;
	}
	for (i = d + CHUNK_MAX; i < len; i++) {
		if (b->dst[i] != (u8)~b->src[i]) {
			snprintf(why, whylen,
				 "byte %zu beyond the in-flight chunk [%zu, %zu) was written",
				 i, d, d + CHUNK_MAX);
			return ATTEMPT_FAIL;
		}
	}
	*boundary = d;
	return ATTEMPT_PASS;
}

/* 6: the channel still works: fresh copy into a cleared buffer. */
static bool fresh_copy(struct dma_chan *chan, struct abort_bufs *b, char *why, size_t whylen)
{
	struct abort_ctx ctx = { };
	dma_cookie_t cookie;

	memset(b->dst, 0, FRESH_LEN);
	cookie = submit(chan, b, FRESH_LEN, &ctx);
	if (cookie < 0) {
		snprintf(why, whylen, "fresh copy: prep/submit failed (%d)", cookie);
		return false;
	}
	dma_async_issue_pending(chan);
	if (!wait_for_completion_timeout(&ctx.done, msecs_to_jiffies(2000))) {
		dmaengine_terminate_sync(chan);
		snprintf(why, whylen, "fresh copy: no completion in 2 s");
		return false;
	}
	if (ctx.result != DMA_TRANS_NOERROR ||
	    dmaengine_tx_status(chan, cookie, NULL) != DMA_COMPLETE) {
		snprintf(why, whylen, "fresh copy: completed with result %d", ctx.result);
		return false;
	}
	if (memcmp(b->dst, b->src, FRESH_LEN)) {
		snprintf(why, whylen, "fresh copy: data mismatch");
		return false;
	}
	return true;
}

static int test_channel(unsigned int ch)
{
	enum attempt_result res = ATTEMPT_FAIL;
	struct abort_bufs b = { };
	unsigned int attempt = 0;
	size_t len = 0, d = 0;
	struct dma_chan *chan;
	dma_cap_mask_t mask;
	char why[160] = "";
	u32 residue = 0;

	dma_cap_zero(mask);
	dma_cap_set(DMA_MEMCPY, mask);
	chan = dma_request_channel(mask, chipsim_filter, (void *)(uintptr_t)ch);
	if (!chan) {
		pr_info("ch%u: FAIL cannot request channel attempts=0 inconclusive=0\n", ch);
		return -ENODEV;
	}
	if (alloc_bufs(&b, chan->device->dev)) {
		snprintf(why, sizeof(why), "cannot allocate 2 x %u coherent bytes", SZ_4M);
		goto out_release;
	}

	while (attempt < ABORT_ATTEMPTS) {
		len = min_t(size_t, (size_t)ABORT_LEN_FIRST << attempt, b.size);
		attempt++;
		res = abort_once(chan, ch, &b, len, &d, &residue, why, sizeof(why));
		if (res != ATTEMPT_INCONCLUSIVE)
			break;
	}
	if (res == ATTEMPT_INCONCLUSIVE)
		snprintf(why, sizeof(why),
			 "inconclusive: copy finished before terminate in all %u attempts (last %zu bytes)",
			 attempt, len);
	else if (res == ATTEMPT_PASS)
		fresh_copy(chan, &b, why, sizeof(why));
	free_bufs(&b);

out_release:
	if (why[0])
		pr_info("%s: FAIL %s attempts=%u inconclusive=%u\n", dma_chan_name(chan), why,
			attempt, attempt - (res != ATTEMPT_INCONCLUSIVE && attempt));
	else
		pr_info("%s: PASS aborted at %zu of %zu bytes (residue %u before terminate) attempts=%u inconclusive=%u, fresh %u-byte copy ok\n",
			dma_chan_name(chan), d, len, residue, attempt, attempt - 1, FRESH_LEN);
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
