// SPDX-License-Identifier: GPL-2.0
/*
 * dmaengine driver for the ChipSim DMA engine, a 4-channel descriptor-based
 * memory-to-memory DMA block of the ChipSim virtual platform. The hardware is
 * described in docs/REGISTERS.md (spec 1.0); register names below follow it.
 *
 * Model:
 *  - One virt-dma channel per hardware channel, DMA_MEMCPY only.
 *  - One 32-byte hardware descriptor per transaction, flagged LAST, taken from
 *    a per-channel coherent dma_pool. Issued transactions run one at a time per
 *    channel: the interrupt handler completes the active one and starts the
 *    next (no hardware chaining of queued transactions).
 *  - One level-high interrupt per channel. Only DONE and ERR are unmasked.
 *
 * IRQ_STATUS is a single W1C register shared by the four channels. Each
 * channel's handler acknowledges exactly the bits it read, and only its own
 * channel's bits, so it can never clear an event another channel's handler has
 * not seen yet. A bit the hardware sets again at the instant of the W1C stays
 * set (spec 4.4, "set wins"), keeps the line high and re-fires, so no event is
 * lost to the acknowledge. Status read, acknowledge and descriptor bookkeeping
 * all happen under the channel's vc.lock, which also serialises them against
 * terminate_all (see csdma_abort()).
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/dmapool.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_dma.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/* Private to drivers/dma/: found through -I$(CHIPSIM_KSRC)/drivers/dma, see Kbuild. */
#include "virt-dma.h"

/* Generated from spec/chipsim_dma.yaml (repo include/), see Kbuild. */
#include "chipsim_dma_regs.h"

#define CSDMA_DRV_NAME		"chipsim-dma"

/* ABORT takes effect at the register write (spec 4.3); allow generous slack. */
#define CSDMA_ABORT_TIMEOUT_US	100

/* Hardware descriptor, spec section 3 (little-endian). */
struct csdma_hw_desc {
	__le64 src;
	__le64 dst;
	__le32 len;
	__le32 flags;
	__le64 next;
};

static_assert(sizeof(struct csdma_hw_desc) == CSDMA_DESC_SIZE);
static_assert(offsetof(struct csdma_hw_desc, src) == CSDMA_DESC_SRC);
static_assert(offsetof(struct csdma_hw_desc, dst) == CSDMA_DESC_DST);
static_assert(offsetof(struct csdma_hw_desc, len) == CSDMA_DESC_LEN);
static_assert(offsetof(struct csdma_hw_desc, flags) == CSDMA_DESC_FLAGS);
static_assert(offsetof(struct csdma_hw_desc, next) == CSDMA_DESC_NEXT);
static_assert((1 << DMAENGINE_ALIGN_8_BYTES) == CSDMA_ADDR_ALIGN);

struct csdma_desc {
	struct virt_dma_desc vd;
	struct csdma_hw_desc *hw;
	dma_addr_t hw_dma;
	u32 len;
};

struct csdma_stats {
	u64 transfers;		/* completed without error */
	u64 bytes;		/* bytes of those transfers */
	u64 errors;		/* completed with an ERR interrupt */
	u64 aborts;		/* in-flight transfers stopped by terminate_all */
	u32 last_err;		/* ERR_CODE of the last error */
};

struct csdma_device;

struct csdma_chan {
	struct virt_dma_chan vc;
	struct csdma_device *csdev;
	void __iomem *regs;		/* this channel's register block */
	unsigned int id;
	int irq;
	struct dma_pool *pool;		/* hardware descriptors */
	struct debugfs_regset32 regset;

	/* Protected by vc.lock */
	struct csdma_desc *active;	/* owned by the hardware */
	struct csdma_stats stats;
};

struct csdma_device {
	struct dma_device dma;
	struct device *dev;
	void __iomem *base;
	u32 ctrl;			/* CH_CTRL value: ENABLE | BURST */
	struct dentry *debugfs;
	struct debugfs_regset32 regset;
	struct csdma_chan chan[CSDMA_NUM_CH];
};

static struct dentry *csdma_debugfs_root;

static inline struct csdma_chan *to_csdma_chan(struct dma_chan *chan)
{
	return container_of(chan, struct csdma_chan, vc.chan);
}

static inline struct csdma_desc *to_csdma_desc(struct virt_dma_desc *vd)
{
	return container_of(vd, struct csdma_desc, vd);
}

static inline struct device *chan2dev(struct csdma_chan *c)
{
	return c->csdev->dev;
}

static inline u32 csdma_ch_read(struct csdma_chan *c, u32 reg)
{
	return readl(c->regs + reg);
}

static inline void csdma_ch_write(struct csdma_chan *c, u32 reg, u32 val)
{
	writel(val, c->regs + reg);
}

/* Acknowledge @bits of IRQ_STATUS. Callers pass only their own channel's bits. */
static inline void csdma_irq_ack(struct csdma_chan *c, u32 bits)
{
	writel(bits, c->csdev->base + CSDMA_IRQ_STATUS);
}

static void csdma_desc_free(struct virt_dma_desc *vd)
{
	struct csdma_chan *c = to_csdma_chan(vd->tx.chan);
	struct csdma_desc *d = to_csdma_desc(vd);

	dma_pool_free(c->pool, d->hw, d->hw_dma);
	kfree(d);
}

/* Hand the next issued descriptor, if any, to the (idle) hardware. */
static void csdma_start_next(struct csdma_chan *c)
{
	struct virt_dma_desc *vd;
	struct csdma_desc *d;

	lockdep_assert_held(&c->vc.lock);

	vd = vchan_next_desc(&c->vc);
	if (!vd) {
		c->active = NULL;
		return;
	}
	list_del(&vd->node);
	d = to_csdma_desc(vd);
	c->active = d;

	csdma_ch_write(c, CSDMA_CH_DESC_LO, lower_32_bits(d->hw_dma));
	csdma_ch_write(c, CSDMA_CH_DESC_HI, upper_32_bits(d->hw_dma));
	/* writel() orders the descriptor stores before the START doorbell. */
	csdma_ch_write(c, CSDMA_CH_CTRL, c->csdev->ctrl | CSDMA_CH_CTRL_START);
}

static enum dmaengine_tx_result csdma_err_result(u32 code)
{
	switch (code) {
	case CSDMA_ERR_SRC_BUSERR:
		return DMA_TRANS_READ_FAILED;
	case CSDMA_ERR_DST_BUSERR:
		return DMA_TRANS_WRITE_FAILED;
	default:
		return DMA_TRANS_ABORTED;
	}
}

static const char *csdma_err_name(u32 code)
{
	static const char * const names[] = {
		[CSDMA_ERR_NONE]	= "none",
		[CSDMA_ERR_DESC_BUSERR]	= "descriptor bus error",
		[CSDMA_ERR_SRC_BUSERR]	= "source bus error",
		[CSDMA_ERR_DST_BUSERR]	= "destination bus error",
		[CSDMA_ERR_DESC_ALIGN]	= "descriptor misaligned",
		[CSDMA_ERR_ZERO_LEN]	= "zero length",
		[CSDMA_ERR_CHAIN_LEN]	= "chain too long",
		[CSDMA_ERR_ABORTED]	= "aborted",
		[CSDMA_ERR_ADDR_ALIGN]	= "address misaligned",
	};

	return code < ARRAY_SIZE(names) && names[code] ? names[code] : "unknown";
}

/*
 * The active transfer failed. The channel is now idle with CH_STATUS.ERROR
 * set; the next START clears that, so recovery is just starting the next
 * descriptor. The failed one completes with a dmaengine_result that says why
 * and how much of it was copied.
 */
static void csdma_complete_error(struct csdma_chan *c, struct csdma_desc *d)
{
	u32 status = csdma_ch_read(c, CSDMA_CH_STATUS);
	u32 done = csdma_ch_read(c, CSDMA_CH_BYTES_DONE);
	u32 code = FIELD_GET(CSDMA_CH_STATUS_ERR_MASK, status);

	d->vd.tx_result.result = csdma_err_result(code);
	d->vd.tx_result.residue = d->len - min(done, d->len);
	c->stats.errors++;
	c->stats.last_err = code;
	dev_err_ratelimited(chan2dev(c),
			    "ch%u: transfer failed: %s (ERR_CODE %u), %u of %u bytes copied\n",
			    c->id, csdma_err_name(code), code, done, d->len);
	vchan_cookie_complete(&d->vd);
}

static irqreturn_t csdma_irq(int irq, void *data)
{
	struct csdma_chan *c = data;
	struct csdma_desc *d;
	u32 pending;

	spin_lock(&c->vc.lock);

	pending = readl(c->csdev->base + CSDMA_IRQ_STATUS) & CSDMA_IRQ_CH_ALL(c->id);
	if (!pending) {
		spin_unlock(&c->vc.lock);
		return IRQ_NONE;
	}
	/* Exactly the bits seen, this channel's only: see the comment at the top. */
	csdma_irq_ack(c, pending);

	d = c->active;
	if (!d)
		goto out;	/* nothing in flight: event of a terminated transfer */

	if (pending & CSDMA_IRQ_ERR(c->id)) {
		csdma_complete_error(c, d);
	} else if (pending & CSDMA_IRQ_DONE(c->id)) {
		c->stats.transfers++;
		c->stats.bytes += d->len;
		vchan_cookie_complete(&d->vd);
	} else {
		goto out;	/* DESC only: never unmasked, nothing to do */
	}
	csdma_start_next(c);
out:
	spin_unlock(&c->vc.lock);
	return IRQ_HANDLED;
}

/*
 * Stop the active transfer. Called with vc.lock held, so the IRQ handler is
 * not between its status read and its bookkeeping. ABORT is honoured at the
 * write if the chain is still running; if the chain finished first, ABORT is
 * ignored (spec 4.4) and DONE is pending instead. Either way the channel is
 * idle afterwards, nothing can raise a new event for it, and clearing all its
 * IRQ_STATUS bits leaves no stale event for the next transfer to inherit
 * (START does not clear IRQ_STATUS).
 */
static void csdma_abort(struct csdma_chan *c)
{
	u32 status;
	int ret;

	lockdep_assert_held(&c->vc.lock);

	csdma_ch_write(c, CSDMA_CH_CTRL, c->csdev->ctrl | CSDMA_CH_CTRL_ABORT);
	ret = readl_poll_timeout_atomic(c->regs + CSDMA_CH_STATUS, status,
					!(status & CSDMA_CH_STATUS_BUSY), 1,
					CSDMA_ABORT_TIMEOUT_US);
	if (ret)
		dev_err(chan2dev(c), "ch%u: still busy %u us after ABORT (CH_STATUS 0x%08x)\n",
			c->id, CSDMA_ABORT_TIMEOUT_US, status);
	else if ((status & CSDMA_CH_STATUS_ERROR) &&
		 FIELD_GET(CSDMA_CH_STATUS_ERR_MASK, status) == CSDMA_ERR_ABORTED)
		c->stats.aborts++;

	csdma_irq_ack(c, CSDMA_IRQ_CH_ALL(c->id));
}

static int csdma_terminate_all(struct dma_chan *chan)
{
	struct csdma_chan *c = to_csdma_chan(chan);
	unsigned long flags;
	LIST_HEAD(head);

	spin_lock_irqsave(&c->vc.lock, flags);
	if (c->active) {
		csdma_abort(c);
		vchan_terminate_vdesc(&c->active->vd);
		c->active = NULL;
	}
	vchan_get_all_descriptors(&c->vc, &head);
	spin_unlock_irqrestore(&c->vc.lock, flags);

	vchan_dma_desc_free_list(&c->vc, &head);
	return 0;
}

static void csdma_synchronize(struct dma_chan *chan)
{
	struct csdma_chan *c = to_csdma_chan(chan);

	synchronize_irq(c->irq);
	vchan_synchronize(&c->vc);
}

static void csdma_issue_pending(struct dma_chan *chan)
{
	struct csdma_chan *c = to_csdma_chan(chan);
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (vchan_issue_pending(&c->vc) && !c->active)
		csdma_start_next(c);
	spin_unlock_irqrestore(&c->vc.lock, flags);
}

static enum dma_status csdma_tx_status(struct dma_chan *chan, dma_cookie_t cookie,
				       struct dma_tx_state *state)
{
	struct csdma_chan *c = to_csdma_chan(chan);
	struct virt_dma_desc *vd;
	enum dma_status ret;
	unsigned long flags;
	u32 residue = 0;

	ret = dma_cookie_status(chan, cookie, state);
	if (ret == DMA_COMPLETE || !state)
		return ret;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (c->active && c->active->vd.tx.cookie == cookie) {
		u32 done = csdma_ch_read(c, CSDMA_CH_BYTES_DONE);

		residue = c->active->len - min(done, c->active->len);
	} else {
		vd = vchan_find_desc(&c->vc, cookie);
		if (vd)
			residue = to_csdma_desc(vd)->len;
	}
	spin_unlock_irqrestore(&c->vc.lock, flags);

	dma_set_residue(state, residue);
	return ret;
}

static struct dma_async_tx_descriptor *
csdma_prep_dma_memcpy(struct dma_chan *chan, dma_addr_t dst, dma_addr_t src,
		      size_t len, unsigned long flags)
{
	struct csdma_chan *c = to_csdma_chan(chan);
	struct csdma_desc *d;

	if (!len || len > U32_MAX)
		return NULL;
	if (!IS_ALIGNED(src | dst, CSDMA_ADDR_ALIGN)) {
		dev_dbg(chan2dev(c), "ch%u: memcpy %pad -> %pad not %u-byte aligned\n",
			c->id, &src, &dst, CSDMA_ADDR_ALIGN);
		return NULL;
	}

	d = kzalloc(sizeof(*d), GFP_NOWAIT);
	if (!d)
		return NULL;
	d->hw = dma_pool_zalloc(c->pool, GFP_NOWAIT, &d->hw_dma);
	if (!d->hw) {
		kfree(d);
		return NULL;
	}
	d->len = len;
	d->hw->src = cpu_to_le64(src);
	d->hw->dst = cpu_to_le64(dst);
	d->hw->len = cpu_to_le32(len);
	d->hw->flags = cpu_to_le32(CSDMA_DESC_F_LAST);

	return vchan_tx_prep(&c->vc, &d->vd, flags);
}

static int csdma_alloc_chan_resources(struct dma_chan *chan)
{
	struct csdma_chan *c = to_csdma_chan(chan);

	c->pool = dma_pool_create(dma_chan_name(chan), chan2dev(c), CSDMA_DESC_SIZE,
				  CSDMA_DESC_ALIGN, 0);
	return c->pool ? 0 : -ENOMEM;
}

static void csdma_free_chan_resources(struct dma_chan *chan)
{
	struct csdma_chan *c = to_csdma_chan(chan);

	csdma_terminate_all(chan);
	csdma_synchronize(chan);
	vchan_free_chan_resources(&c->vc);
	dma_pool_destroy(c->pool);
	c->pool = NULL;
}

/* 64-bit PERF counters: halves are not latched (spec 7), so read HI, LO, HI. */
static u64 csdma_read_counter(struct csdma_device *csdev, u32 lo)
{
	u32 hi, hi2, val;

	hi = readl(csdev->base + lo + 4);
	do {
		hi2 = hi;
		val = readl(csdev->base + lo);
		hi = readl(csdev->base + lo + 4);
	} while (hi != hi2);

	return (u64)hi << 32 | val;
}

static int csdma_stats_show(struct seq_file *s, void *unused)
{
	struct csdma_device *csdev = s->private;
	unsigned int i;

	for (i = 0; i < CSDMA_NUM_CH; i++) {
		struct csdma_chan *c = &csdev->chan[i];
		struct csdma_stats st;
		unsigned long flags;

		spin_lock_irqsave(&c->vc.lock, flags);
		st = c->stats;
		spin_unlock_irqrestore(&c->vc.lock, flags);

		seq_printf(s, "ch%u transfers=%llu bytes=%llu errors=%llu aborts=%llu last_err=%u\n",
			   i, st.transfers, st.bytes, st.errors, st.aborts, st.last_err);
	}
	seq_printf(s, "perf_cycles=%llu\nperf_bytes=%llu\n",
		   csdma_read_counter(csdev, CSDMA_PERF_CYCLES_LO),
		   csdma_read_counter(csdev, CSDMA_PERF_BYTES_LO));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(csdma_stats);

#define CSDMA_REG32(name)	{ #name, CSDMA_##name }

static const struct debugfs_reg32 csdma_global_regs[] = {
	CSDMA_REG32(ID), CSDMA_REG32(VERSION), CSDMA_REG32(CAPS),
	CSDMA_REG32(IRQ_STATUS), CSDMA_REG32(IRQ_MASK),
	CSDMA_REG32(PERF_CYCLES_LO), CSDMA_REG32(PERF_CYCLES_HI),
	CSDMA_REG32(PERF_BYTES_LO), CSDMA_REG32(PERF_BYTES_HI),
};

/* Offsets relative to a channel's register block. */
static const struct debugfs_reg32 csdma_chan_regs[] = {
	CSDMA_REG32(CH_CTRL), CSDMA_REG32(CH_STATUS),
	CSDMA_REG32(CH_DESC_LO), CSDMA_REG32(CH_DESC_HI),
	CSDMA_REG32(CH_CUR_DESC_LO), CSDMA_REG32(CH_CUR_DESC_HI),
	CSDMA_REG32(CH_BYTES_DONE), CSDMA_REG32(CH_DESC_COUNT),
};

static void csdma_debugfs_remove(void *data)
{
	struct csdma_device *csdev = data;

	debugfs_remove_recursive(csdev->debugfs);
}

/*
 * /sys/kernel/debug/chipsim-dma/<device>/{stats,regs,ch<n>/regs}. Register
 * dumps are raw reads: reading CH_* registers has no side effects. Failures
 * here are not fatal (debugfs API convention).
 */
static int csdma_debugfs_init(struct csdma_device *csdev)
{
	unsigned int i;

	csdev->debugfs = debugfs_create_dir(dev_name(csdev->dev), csdma_debugfs_root);
	debugfs_create_file("stats", 0444, csdev->debugfs, csdev, &csdma_stats_fops);

	csdev->regset.regs = csdma_global_regs;
	csdev->regset.nregs = ARRAY_SIZE(csdma_global_regs);
	csdev->regset.base = csdev->base;
	debugfs_create_regset32("regs", 0444, csdev->debugfs, &csdev->regset);

	for (i = 0; i < CSDMA_NUM_CH; i++) {
		struct csdma_chan *c = &csdev->chan[i];
		char name[8];
		struct dentry *dir;

		snprintf(name, sizeof(name), "ch%u", i);
		dir = debugfs_create_dir(name, csdev->debugfs);
		c->regset.regs = csdma_chan_regs;
		c->regset.nregs = ARRAY_SIZE(csdma_chan_regs);
		c->regset.base = c->regs;
		debugfs_create_regset32("regs", 0444, dir, &c->regset);
	}

	return devm_add_action_or_reset(csdev->dev, csdma_debugfs_remove, csdev);
}

/* Undo probe's hardware setup. Runs after the dmaengine device is gone. */
static void csdma_hw_shutdown(void *data)
{
	struct csdma_device *csdev = data;
	unsigned int i;

	/* Stops every channel, masks and clears all interrupts (spec 6). */
	writel(CSDMA_SOFT_RESET_RST, csdev->base + CSDMA_SOFT_RESET);
	for (i = 0; i < CSDMA_NUM_CH; i++)
		tasklet_kill(&csdev->chan[i].vc.task);
}

static void csdma_of_dma_free(void *data)
{
	of_dma_controller_free(data);
}

static int csdma_check_hw(struct csdma_device *csdev, u32 *addr_bits, u32 *burst)
{
	struct device *dev = csdev->dev;
	u32 id, version, caps, nch, max_burst;

	id = readl(csdev->base + CSDMA_ID);
	if (id != CSDMA_ID_VALUE)
		return dev_err_probe(dev, -ENODEV, "unexpected ID 0x%08x (want 0x%08x)\n",
				     id, CSDMA_ID_VALUE);

	version = readl(csdev->base + CSDMA_VERSION);
	if (FIELD_GET(CSDMA_VERSION_MAJOR_MASK, version) !=
	    FIELD_GET(CSDMA_VERSION_MAJOR_MASK, CSDMA_VERSION_VALUE))
		return dev_err_probe(dev, -ENODEV, "unsupported VERSION %u.%u\n",
				     FIELD_GET(CSDMA_VERSION_MAJOR_MASK, version),
				     FIELD_GET(CSDMA_VERSION_MINOR_MASK, version));

	caps = readl(csdev->base + CSDMA_CAPS);
	nch = FIELD_GET(CSDMA_CAPS_NUM_CH_MASK, caps);
	*addr_bits = FIELD_GET(CSDMA_CAPS_ADDR_BITS_MASK, caps);
	max_burst = FIELD_GET(CSDMA_CAPS_MAX_BURST_MASK, caps);
	if (nch != CSDMA_NUM_CH || *addr_bits < 32 || *addr_bits > 64 ||
	    !is_power_of_2(max_burst) ||
	    FIELD_GET(CSDMA_CAPS_BUS_BYTES_MASK, caps) != CSDMA_BUS_BYTES)
		return dev_err_probe(dev, -ENODEV, "unsupported CAPS 0x%08x\n", caps);

	*burst = min_t(u32, ilog2(max_burst), CSDMA_MAX_BURST_LOG2);
	return 0;
}

static int csdma_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct csdma_device *csdev;
	struct dma_device *dd;
	u32 addr_bits, burst, version;
	unsigned int i;
	int ret;

	csdev = devm_kzalloc(dev, sizeof(*csdev), GFP_KERNEL);
	if (!csdev)
		return -ENOMEM;
	csdev->dev = dev;

	csdev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(csdev->base))
		return PTR_ERR(csdev->base);

	ret = csdma_check_hw(csdev, &addr_bits, &burst);
	if (ret)
		return ret;
	csdev->ctrl = CSDMA_CH_CTRL_ENABLE | FIELD_PREP(CSDMA_CH_CTRL_BURST_MASK, burst);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(addr_bits));
	if (ret)
		return dev_err_probe(dev, ret, "no usable %u-bit DMA mask\n", addr_bits);

	/* All channels idle, IRQ_STATUS, IRQ_MASK and PERF counters zero. */
	writel(CSDMA_SOFT_RESET_RST, csdev->base + CSDMA_SOFT_RESET);

	dd = &csdev->dma;
	dd->dev = dev;
	INIT_LIST_HEAD(&dd->channels);
	dma_cap_set(DMA_MEMCPY, dd->cap_mask);
	dd->copy_align = DMAENGINE_ALIGN_8_BYTES;
	dd->directions = BIT(DMA_MEM_TO_MEM);
	dd->src_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_8_BYTES);
	dd->dst_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_8_BYTES);
	dd->residue_granularity = DMA_RESIDUE_GRANULARITY_BURST;
	dd->device_alloc_chan_resources = csdma_alloc_chan_resources;
	dd->device_free_chan_resources = csdma_free_chan_resources;
	dd->device_prep_dma_memcpy = csdma_prep_dma_memcpy;
	dd->device_issue_pending = csdma_issue_pending;
	dd->device_tx_status = csdma_tx_status;
	dd->device_terminate_all = csdma_terminate_all;
	dd->device_synchronize = csdma_synchronize;

	for (i = 0; i < CSDMA_NUM_CH; i++) {
		struct csdma_chan *c = &csdev->chan[i];
		const char *name;

		c->csdev = csdev;
		c->id = i;
		c->regs = csdev->base + CSDMA_CH_BASE(i);
		c->vc.desc_free = csdma_desc_free;
		vchan_init(&c->vc, dd);

		c->irq = platform_get_irq(pdev, i);
		if (c->irq < 0)
			return c->irq;
		name = devm_kasprintf(dev, GFP_KERNEL, "%s:ch%u", dev_name(dev), i);
		if (!name)
			return -ENOMEM;
		ret = devm_request_irq(dev, c->irq, csdma_irq, 0, name, c);
		if (ret)
			return dev_err_probe(dev, ret, "cannot request irq %d\n", c->irq);
	}

	/* Registered after the IRQs, so it runs before they are freed. */
	ret = devm_add_action_or_reset(dev, csdma_hw_shutdown, csdev);
	if (ret)
		return ret;

	writel(CSDMA_IRQ_DONE_MASK | CSDMA_IRQ_ERR_MASK, csdev->base + CSDMA_IRQ_MASK);

	ret = dmaenginem_async_device_register(dd);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register dmaengine device\n");

	ret = of_dma_controller_register(dev->of_node, of_dma_xlate_by_chan_id, dd);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register OF DMA controller\n");
	ret = devm_add_action_or_reset(dev, csdma_of_dma_free, dev->of_node);
	if (ret)
		return ret;

	ret = csdma_debugfs_init(csdev);
	if (ret)
		return ret;

	version = readl(csdev->base + CSDMA_VERSION);
	dev_info(dev, "ChipSim DMA %u.%u: %u channels, %u-bit addresses, %u-beat bursts, irqs %d-%d\n",
		 FIELD_GET(CSDMA_VERSION_MAJOR_MASK, version),
		 FIELD_GET(CSDMA_VERSION_MINOR_MASK, version),
		 CSDMA_NUM_CH, addr_bits, 1u << burst,
		 csdev->chan[0].irq, csdev->chan[CSDMA_NUM_CH - 1].irq);
	return 0;
}

static const struct of_device_id csdma_of_match[] = {
	{ .compatible = CSDMA_COMPATIBLE },
	{ }
};
MODULE_DEVICE_TABLE(of, csdma_of_match);

static struct platform_driver csdma_driver = {
	.probe = csdma_probe,
	.driver = {
		.name = CSDMA_DRV_NAME,
		.of_match_table = csdma_of_match,
	},
};

static int __init csdma_init(void)
{
	int ret;

	csdma_debugfs_root = debugfs_create_dir(CSDMA_DRV_NAME, NULL);
	ret = platform_driver_register(&csdma_driver);
	if (ret)
		debugfs_remove(csdma_debugfs_root);
	return ret;
}
module_init(csdma_init);

static void __exit csdma_exit(void)
{
	platform_driver_unregister(&csdma_driver);
	debugfs_remove(csdma_debugfs_root);
}
module_exit(csdma_exit);

MODULE_DESCRIPTION("ChipSim DMA engine dmaengine driver (virtual platform)");
MODULE_LICENSE("GPL");
