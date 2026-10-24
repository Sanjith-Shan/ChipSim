/*
 * ChipSim DMA engine: 4-channel descriptor-based memory-to-memory DMA.
 *
 * Implements ChipSim docs/REGISTERS.md, spec version 1.0. Section numbers
 * in comments ("spec 4.1") refer to that document.
 *
 * Timing model
 * ------------
 * The spec's reference timing (5.1) is modelled exactly on
 * QEMU_CLOCK_VIRTUAL, per channel and without bus contention (5.2 assigns
 * that to the QEMU model). With CLK_PERIOD_NS = 10 every event lands on an
 * integer nanosecond.
 *
 * The model is lazy. Each busy channel records which step of the chain walk
 * it is in and when that step ends (t_end). Nothing runs while time passes;
 * instead, every register access and every timer callback first "catches up"
 * each channel, replaying in order all steps that ended at or before now,
 * each with its own timestamp. Software therefore always observes exactly
 * the state the reference timing gives at the instant of its access.
 *
 * The timer is only needed for events software can see without an access:
 * interrupt lines. It is armed for the next instant at which IRQ_STATUS may
 * change (descriptor completion with an interrupt, chain end, any failure),
 * which is predicted from the latched descriptor and the memory map. The
 * contents of a not-yet-fetched descriptor are never guessed, so a busy
 * channel also wakes once per descriptor, at the end of its fetch.
 *
 * Spec 4.5 permits this: destination bytes are only defined once their
 * descriptor's completion is visible, and concurrent channels may interleave
 * in any order.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/dma/chipsim_dma.h"
#include "trace.h"

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */

static int64_t cycles_to_ns(uint64_t cycles)
{
    return cycles * CSDMA_CLK_PERIOD_NS;
}

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static bool ch_busy(const ChipsimDmaChannel *ch)
{
    return ch->status & CSDMA_CH_STATUS_BUSY;
}

/* Chunk size n for the chunk starting at byte @pos of the descriptor (4.1) */
static uint32_t chunk_len(const ChipsimDmaChannel *ch, uint32_t pos)
{
    uint64_t s = ch->src + pos;
    uint64_t d = ch->dst + pos;
    uint32_t n = CSDMA_BUS_BYTES << MIN(ch->burst, CSDMA_MAX_BURST_LOG2);

    n = MIN(n, ch->len - pos);
    n = MIN(n, CSDMA_PAGE_SIZE - (s % CSDMA_PAGE_SIZE));
    n = MIN(n, CSDMA_PAGE_SIZE - (d % CSDMA_PAGE_SIZE));
    return n;
}

static uint32_t chunk_beats(uint32_t n)
{
    return DIV_ROUND_UP(n, CSDMA_BUS_BYTES);
}

/*
 * Would an access of @len bytes at @addr succeed on the master port?
 * Addresses above ADDR_BITS are bus errors (spec 3); so is anything the
 * address space does not decode (spec 8: outside RAM on the vector
 * platform).
 */
static bool bus_ok(ChipsimDmaState *s, uint64_t addr, uint64_t len,
                   bool is_write)
{
    if ((addr | (addr + len - 1)) >> CSDMA_ADDR_BITS) {
        return false;
    }
    return address_space_access_valid(&s->as, addr, len, is_write,
                                      MEMTXATTRS_UNSPECIFIED);
}

/* ------------------------------------------------------------------------ */
/* Fault injection (spec 9)                                                 */

static bool fault_enabled(ChipsimDmaState *s)
{
    return s->fault_kind != CHIPSIM_DMA_FAULT_NONE && s->fault_rate;
}

/* xorshift32, the same generator the vector format uses for MF */
static uint32_t fault_rand(ChipsimDmaChannel *ch)
{
    uint32_t x = ch->fault_prng;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    ch->fault_prng = x;
    return x;
}

/*
 * Draw how many clean accesses precede the next injected fault, each access
 * failing independently with probability fault_rate percent. Drawing the
 * gap up front (rather than one coin per access) lets the timer prediction
 * know exactly which future access fails.
 */
static uint32_t fault_draw_gap(ChipsimDmaState *s, ChipsimDmaChannel *ch)
{
    uint32_t gap = 0;

    while (fault_rand(ch) % 100 >= s->fault_rate) {
        gap++;
    }
    return gap;
}

/* Clean accesses of @kind left before an injected fault, or UINT32_MAX */
static uint32_t fault_gap(ChipsimDmaState *s, ChipsimDmaChannel *ch,
                          ChipsimDmaFaultKind kind)
{
    if (!fault_enabled(s) || s->fault_kind != kind) {
        return UINT32_MAX;
    }
    return ch->fault_countdown;
}

/* Account for one access of @kind; true if it must fail */
static bool fault_hit(ChipsimDmaState *s, ChipsimDmaChannel *ch,
                      ChipsimDmaFaultKind kind)
{
    if (fault_gap(s, ch, kind) == UINT32_MAX) {
        return false;
    }
    if (ch->fault_countdown) {
        ch->fault_countdown--;
        return false;
    }
    ch->fault_countdown = fault_draw_gap(s, ch);
    return true;
}

static void fault_reseed(ChipsimDmaState *s, int n)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    uint32_t seed = s->fault_seed + n;

    /* Distinct per-channel streams; xorshift32 must not start at 0 */
    ch->fault_prng = seed ? seed : 1;
    ch->fault_countdown = fault_enabled(s) ? fault_draw_gap(s, ch) : 0;
}

/* ------------------------------------------------------------------------ */
/* Chain walk (spec 4.2)                                                    */

/* Set IRQ_STATUS bits at time @t, remembering when (spec 4.4, set wins) */
static void irq_set(ChipsimDmaState *s, uint32_t bits, int64_t t)
{
    s->irq_status |= bits;
    for (int b = 0; b < 32; b++) {
        if (bits & BIT(b)) {
            s->irq_set_ns[b] = t;
        }
    }
}

/* Leave BUSY at time @t; PERF_CYCLES gains the whole busy time (spec 7) */
static void ch_leave_busy(ChipsimDmaState *s, int n, int64_t t,
                          uint32_t status, uint32_t irq_bit)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    s->perf_cycles += (t - ch->t_start) / CSDMA_CLK_PERIOD_NS;
    ch->status = status;
    ch->phase = CHIPSIM_DMA_IDLE;
    ch->wake = -1;
    irq_set(s, irq_bit, t);
}

static void ch_fail(ChipsimDmaState *s, int n, uint32_t code, int64_t t)
{
    trace_chipsim_dma_error(n, code, s->ch[n].cur_desc, t);
    /* CUR_DESC, BYTES_DONE and DESC_COUNT keep their values */
    ch_leave_busy(s, n, t,
                  CSDMA_CH_STATUS_ERROR | (code << CSDMA_CH_STATUS_ERR_SHIFT),
                  CSDMA_IRQ_ERR(n));
}

/* Step 2.1 to 2.3, at the instant the fetch of descriptor "cur" begins */
static void ch_begin_fetch(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    if (ch->desc_count == CSDMA_MAX_CHAIN) {
        ch_fail(s, n, CSDMA_ERR_CHAIN_LEN, t);
        return;
    }
    if (ch->cur_desc % CSDMA_DESC_ALIGN) {
        ch_fail(s, n, CSDMA_ERR_DESC_ALIGN, t);
        return;
    }
    /* BURST is sampled at the instant the fetch begins (spec 2.2) */
    ch->burst = (ch->ctrl & CSDMA_CH_CTRL_BURST_MASK) >>
                CSDMA_CH_CTRL_BURST_SHIFT;
    ch->phase = CHIPSIM_DMA_FETCH;
    ch->t_end = t + cycles_to_ns(s->lat_rd + CSDMA_FETCH_BEATS);
}

static void ch_begin_chunk(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    ch->chunk = chunk_len(ch, ch->pos);
    ch->phase = CHIPSIM_DMA_READ;
    ch->t_end = t + cycles_to_ns(s->lat_rd + chunk_beats(ch->chunk));
}

/* End of the descriptor fetch burst: step 2.4 */
static void ch_fetch_done(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    uint8_t raw[CSDMA_DESC_SIZE];

    if (fault_hit(s, ch, CHIPSIM_DMA_FAULT_DESC) ||
        !bus_ok(s, ch->cur_desc, sizeof(raw), false) ||
        address_space_read(&s->as, ch->cur_desc, MEMTXATTRS_UNSPECIFIED,
                           raw, sizeof(raw)) != MEMTX_OK) {
        ch_fail(s, n, CSDMA_ERR_DESC_BUSERR, t);
        return;
    }
    ch->src = ldq_le_p(raw + CSDMA_DESC_SRC);
    ch->dst = ldq_le_p(raw + CSDMA_DESC_DST);
    ch->len = ldl_le_p(raw + CSDMA_DESC_LEN);
    ch->flags = ldl_le_p(raw + CSDMA_DESC_FLAGS);
    ch->next = ldq_le_p(raw + CSDMA_DESC_NEXT);
    trace_chipsim_dma_desc_fetch(n, ch->cur_desc, ch->src, ch->dst, ch->len,
                                 ch->flags, ch->next, t);
    ch->phase = CHIPSIM_DMA_DECODE;
    ch->t_end = t + cycles_to_ns(CSDMA_T_DEC);
}

/* End of decode: step 2.5 */
static void ch_decode_done(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    if (ch->len == 0) {
        ch_fail(s, n, CSDMA_ERR_ZERO_LEN, t);
    } else if ((ch->src | ch->dst) % CSDMA_ADDR_ALIGN) {
        ch_fail(s, n, CSDMA_ERR_ADDR_ALIGN, t);
    } else {
        ch->pos = 0;
        ch_begin_chunk(s, n, t);
    }
}

/* End of a chunk's read burst: all n source bytes are read (4.1 step 1) */
static void ch_read_done(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    uint64_t addr = ch->src + ch->pos;

    if (fault_hit(s, ch, CHIPSIM_DMA_FAULT_SRC) ||
        !bus_ok(s, addr, ch->chunk, false) ||
        address_space_read(&s->as, addr, MEMTXATTRS_UNSPECIFIED,
                           ch->buf, ch->chunk) != MEMTX_OK) {
        ch_fail(s, n, CSDMA_ERR_SRC_BUSERR, t);
        return;
    }
    ch->phase = CHIPSIM_DMA_WRITE;
    ch->t_end = t + cycles_to_ns(s->lat_wr + chunk_beats(ch->chunk));
}

/*
 * End of a chunk's write burst (4.1 step 2). The whole destination range
 * is validated before the first byte is stored, so a failing chunk writes
 * nothing. Then steps 2.6 to 2.8.
 */
static void ch_write_done(ChipsimDmaState *s, int n, int64_t t)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    uint64_t addr = ch->dst + ch->pos;

    if (fault_hit(s, ch, CHIPSIM_DMA_FAULT_DST) ||
        !bus_ok(s, addr, ch->chunk, true) ||
        address_space_write(&s->as, addr, MEMTXATTRS_UNSPECIFIED,
                            ch->buf, ch->chunk) != MEMTX_OK) {
        ch_fail(s, n, CSDMA_ERR_DST_BUSERR, t);
        return;
    }
    ch->bytes_done += ch->chunk;
    s->perf_bytes += ch->chunk;
    ch->pos += ch->chunk;
    if (ch->pos < ch->len) {
        ch_begin_chunk(s, n, t);
        return;
    }

    ch->desc_count++;
    trace_chipsim_dma_desc_done(n, ch->desc_count, t);
    if ((ch->flags & CSDMA_DESC_F_IRQ) ||
        (ch->ctrl & CSDMA_CH_CTRL_DESC_IRQ_ALL)) {
        irq_set(s, CSDMA_IRQ_DESC(n), t);
    }
    if (ch->flags & CSDMA_DESC_F_LAST) {
        trace_chipsim_dma_complete(n, ch->bytes_done, t);
        ch_leave_busy(s, n, t, CSDMA_CH_STATUS_DONE, CSDMA_IRQ_DONE(n));
        return;
    }
    ch->cur_desc = ch->next;
    ch_begin_fetch(s, n, t);
}

/* Replay every step of channel @n that ends at or before @now */
static void ch_catch_up(ChipsimDmaState *s, int n, int64_t now)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    uint32_t chunks = 0;

    while (ch->phase != CHIPSIM_DMA_IDLE && ch->t_end <= now) {
        int64_t t = ch->t_end;

        switch (ch->phase) {
        case CHIPSIM_DMA_FETCH:
            ch_fetch_done(s, n, t);
            break;
        case CHIPSIM_DMA_DECODE:
            ch_decode_done(s, n, t);
            break;
        case CHIPSIM_DMA_READ:
            ch_read_done(s, n, t);
            break;
        case CHIPSIM_DMA_WRITE:
            chunks++;
            ch_write_done(s, n, t);
            break;
        default:
            g_assert_not_reached();
        }
    }
    if (chunks) {
        trace_chipsim_dma_chunks(n, chunks, ch->bytes_done, now);
    }
}

/*
 * Predict the next instant channel @n needs the timer: the next moment
 * IRQ_STATUS may change, or the end of the next descriptor fetch, whichever
 * is first. Pure: replays the remaining chunks of the latched descriptor on
 * paper. INT64_MAX when idle.
 */
static int64_t ch_predict(ChipsimDmaState *s, int n)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    uint32_t src_gap = fault_gap(s, ch, CHIPSIM_DMA_FAULT_SRC);
    uint32_t dst_gap = fault_gap(s, ch, CHIPSIM_DMA_FAULT_DST);
    uint32_t pos = ch->pos, chunk = ch->chunk;
    int64_t t = ch->t_end;   /* end of the step the channel is in */
    bool need_read = true;   /* the current chunk's read is still ahead */
    bool all_ok;

    switch (ch->phase) {
    case CHIPSIM_DMA_IDLE:
        return INT64_MAX;
    case CHIPSIM_DMA_FETCH:
        return t;
    case CHIPSIM_DMA_DECODE:
        if (ch->len == 0 || (ch->src | ch->dst) % CSDMA_ADDR_ALIGN) {
            return t;
        }
        pos = 0;
        chunk = chunk_len(ch, pos);
        t += cycles_to_ns(s->lat_rd + chunk_beats(chunk));
        break;
    case CHIPSIM_DMA_READ:
        break;
    case CHIPSIM_DMA_WRITE:
        need_read = false;
        break;
    }

    /* Common case: the rest of both ranges is plain RAM */
    all_ok = bus_ok(s, ch->src + pos, ch->len - pos, false) &&
             bus_ok(s, ch->dst + pos, ch->len - pos, true);

    for (;;) {
        if (need_read) {
            /* t is the end of this chunk's read burst */
            if (src_gap == 0 ||
                (!all_ok && !bus_ok(s, ch->src + pos, chunk, false))) {
                return t;
            }
            src_gap -= src_gap != UINT32_MAX;
            t += cycles_to_ns(s->lat_wr + chunk_beats(chunk));
        }
        /* t is the end of this chunk's write burst */
        if (dst_gap == 0 ||
            (!all_ok && !bus_ok(s, ch->dst + pos, chunk, true))) {
            return t;
        }
        dst_gap -= dst_gap != UINT32_MAX;
        pos += chunk;
        if (pos == ch->len) {
            break;
        }
        chunk = chunk_len(ch, pos);
        t += cycles_to_ns(s->lat_rd + chunk_beats(chunk));
        need_read = true;
    }

    /*
     * The descriptor completes at t. Wake then if that raises DESC or DONE,
     * or if the next fetch fails the instant it begins (CHAIN_LEN,
     * DESC_ALIGN); otherwise at the end of the next fetch.
     */
    if ((ch->flags & (CSDMA_DESC_F_IRQ | CSDMA_DESC_F_LAST)) ||
        (ch->ctrl & CSDMA_CH_CTRL_DESC_IRQ_ALL) ||
        ch->desc_count + 1 == CSDMA_MAX_CHAIN ||
        ch->next % CSDMA_DESC_ALIGN) {
        return t;
    }
    return t + cycles_to_ns(s->lat_rd + CSDMA_FETCH_BEATS);
}

/* ------------------------------------------------------------------------ */
/* Interrupts, timer, synchronisation                                       */

static void update_irqs(ChipsimDmaState *s)
{
    uint32_t active = s->irq_status & s->irq_mask;

    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        bool level = active & CSDMA_IRQ_CH_ALL(n);

        if (level != s->irq_level[n]) {
            s->irq_level[n] = level;
            trace_chipsim_dma_irq(n, level);
            qemu_set_irq(s->irq[n], level);
        }
    }
}

static void rearm_timer(ChipsimDmaState *s)
{
    int64_t now = now_ns();
    int64_t next = INT64_MAX;

    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        ChipsimDmaChannel *ch = &s->ch[n];

        if (ch->wake < 0 || ch->wake <= now) {
            ch->wake = ch_predict(s, n);
        }
        next = MIN(next, ch->wake);
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

/* Bring every channel up to the current instant */
static void sync_channels(ChipsimDmaState *s)
{
    int64_t now = now_ns();

    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        ch_catch_up(s, n, now);
    }
}

/* Publish the effects of a catch-up or a register write */
static void settle(ChipsimDmaState *s)
{
    update_irqs(s);
    rearm_timer(s);
}

static void chipsim_dma_timer_cb(void *opaque)
{
    ChipsimDmaState *s = opaque;

    sync_channels(s);
    settle(s);
}

/* ------------------------------------------------------------------------ */
/* Reset (spec 6)                                                           */

static void chipsim_dma_do_reset(ChipsimDmaState *s)
{
    trace_chipsim_dma_reset();
    timer_del(s->timer);
    s->irq_status = 0;
    for (int b = 0; b < 32; b++) {
        s->irq_set_ns[b] = INT64_MIN;
    }
    s->irq_mask = 0;
    s->perf_cycles = 0;
    s->perf_bytes = 0;
    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        memset(&s->ch[n], 0, sizeof(s->ch[n]));
        s->ch[n].wake = -1;
        fault_reseed(s, n);
    }
    update_irqs(s);
}

static void chipsim_dma_reset(DeviceState *dev)
{
    chipsim_dma_do_reset(CHIPSIM_DMA(dev));
}

/* ------------------------------------------------------------------------ */
/* Register interface (spec 2)                                              */

/*
 * CH_CTRL write. Order from spec 2.2: store ENABLE, DESC_IRQ_ALL and BURST,
 * then evaluate ABORT, then START.
 */
static void ch_ctrl_write(ChipsimDmaState *s, int n, uint32_t val)
{
    ChipsimDmaChannel *ch = &s->ch[n];
    int64_t now = now_ns();

    ch->ctrl = val & CSDMA_CH_CTRL_RW_MASK;
    ch->wake = -1; /* DESC_IRQ_ALL may have changed */

    /*
     * Abort takes effect at the instant of the write (4.3). The catch-up
     * already applied every event at or before now (4.4), so a chain that
     * finishes at this very instant is no longer BUSY and the ABORT is
     * ignored. The in-flight chunk is dropped without writing anything,
     * one of the outcomes 4.3 allows. Its leftover burst would hold the
     * bus (5.2), but that is contention, which this model does not model:
     * a START in the same write fetches at once.
     */
    if ((val & CSDMA_CH_CTRL_ABORT) && ch_busy(ch)) {
        trace_chipsim_dma_abort(n, now);
        ch_fail(s, n, CSDMA_ERR_ABORTED, now);
    }

    if ((val & CSDMA_CH_CTRL_START) && (ch->ctrl & CSDMA_CH_CTRL_ENABLE) &&
        !ch_busy(ch)) {
        trace_chipsim_dma_start(n, ch->desc_head, now);
        ch->status = CSDMA_CH_STATUS_BUSY;
        ch->bytes_done = 0;
        ch->desc_count = 0;
        ch->cur_desc = ch->desc_head;
        ch->t_start = now;
        ch_begin_fetch(s, n, now);
    }
}

static uint32_t ch_reg_read(ChipsimDmaState *s, int n, hwaddr reg)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    switch (reg) {
    case CSDMA_CH_CTRL:
        return ch->ctrl;
    case CSDMA_CH_STATUS:
        return ch->status;
    case CSDMA_CH_DESC_LO:
        return ch->desc_head;
    case CSDMA_CH_DESC_HI:
        return ch->desc_head >> 32;
    case CSDMA_CH_CUR_DESC_LO:
        return ch->cur_desc;
    case CSDMA_CH_CUR_DESC_HI:
        return ch->cur_desc >> 32;
    case CSDMA_CH_BYTES_DONE:
        return ch->bytes_done;
    case CSDMA_CH_DESC_COUNT:
        return ch->desc_count;
    default:
        return 0; /* RAZ */
    }
}

static void ch_reg_write(ChipsimDmaState *s, int n, hwaddr reg, uint32_t val)
{
    ChipsimDmaChannel *ch = &s->ch[n];

    switch (reg) {
    case CSDMA_CH_CTRL:
        ch_ctrl_write(s, n, val);
        break;
    case CSDMA_CH_DESC_LO:
        if (!ch_busy(ch)) {
            ch->desc_head = deposit64(ch->desc_head, 0, 32, val);
        }
        break;
    case CSDMA_CH_DESC_HI:
        if (!ch_busy(ch)) {
            ch->desc_head = deposit64(ch->desc_head, 32, 32,
                                      val & CSDMA_CH_DESC_HI_MASK);
        }
        break;
    default:
        break; /* RO registers and holes: WI */
    }
}

/* Channel register window, or -1 for a global offset */
static int ch_of(hwaddr offset)
{
    if (offset < CSDMA_CH_BASE(0) || offset >= CSDMA_CH_BASE(CSDMA_NUM_CH)) {
        return -1;
    }
    return (offset - CSDMA_CH_BASE(0)) / CSDMA_CH_STRIDE;
}

static uint64_t chipsim_dma_read(void *opaque, hwaddr offset, unsigned size)
{
    ChipsimDmaState *s = opaque;
    int n = ch_of(offset);
    uint32_t val;

    sync_channels(s);

    if (n >= 0) {
        val = ch_reg_read(s, n, offset % CSDMA_CH_STRIDE);
    } else {
        switch (offset) {
        case CSDMA_ID:
            val = CSDMA_ID_VALUE;
            break;
        case CSDMA_VERSION:
            val = CSDMA_VERSION_VALUE;
            break;
        case CSDMA_CAPS:
            val = CSDMA_CAPS_VALUE;
            break;
        case CSDMA_IRQ_STATUS:
            val = s->irq_status;
            break;
        case CSDMA_IRQ_MASK:
            val = s->irq_mask;
            break;
        case CSDMA_PERF_CYCLES_LO:
            val = s->perf_cycles;
            break;
        case CSDMA_PERF_CYCLES_HI:
            val = s->perf_cycles >> 32;
            break;
        case CSDMA_PERF_BYTES_LO:
            val = s->perf_bytes;
            break;
        case CSDMA_PERF_BYTES_HI:
            val = s->perf_bytes >> 32;
            break;
        default:
            val = 0; /* SOFT_RESET reads 0; holes are RAZ */
            break;
        }
    }

    trace_chipsim_dma_read(offset, val);
    settle(s);
    return val;
}

static void chipsim_dma_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    ChipsimDmaState *s = opaque;
    int n = ch_of(offset);
    uint32_t val = value;

    trace_chipsim_dma_write(offset, val);
    sync_channels(s);

    if (n >= 0) {
        ch_reg_write(s, n, offset % CSDMA_CH_STRIDE, val);
    } else {
        switch (offset) {
        case CSDMA_SOFT_RESET:
            if (val & CSDMA_SOFT_RESET_RST) {
                chipsim_dma_do_reset(s);
            }
            break;
        case CSDMA_IRQ_STATUS: {
            /*
             * W1C. A bit the hardware set at this same instant survives
             * (4.4: set wins over clear), so no interrupt is lost to an
             * acknowledge that races with it.
             */
            int64_t now = now_ns();
            uint32_t clear = val & CSDMA_IRQ_VALID_MASK;

            for (int b = 0; b < 32; b++) {
                if ((clear & BIT(b)) && s->irq_set_ns[b] == now) {
                    clear &= ~BIT(b);
                }
            }
            s->irq_status &= ~clear;
            break;
        }
        case CSDMA_IRQ_MASK:
            s->irq_mask = val & CSDMA_IRQ_VALID_MASK;
            break;
        default:
            break; /* RO registers and holes: WI */
        }
    }

    settle(s);
}

/* Only aligned 32-bit accesses are defined; others are bus errors (1) */
static const MemoryRegionOps chipsim_dma_ops = {
    .read = chipsim_dma_read,
    .write = chipsim_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
        .unaligned = false,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* ------------------------------------------------------------------------ */
/* Migration                                                                */

static int chipsim_dma_pre_save(void *opaque)
{
    ChipsimDmaState *s = opaque;

    s->saved_clock_ns = now_ns();
    return 0;
}

/*
 * Engine timestamps are absolute QEMU_CLOCK_VIRTUAL values. The destination
 * clock need not have the same origin (it does not under qtest), so shift
 * them by the difference; a transfer in flight then resumes with exactly
 * the latency it had left.
 */
static int chipsim_dma_post_load(void *opaque, int version_id)
{
    ChipsimDmaState *s = opaque;
    int64_t delta = now_ns() - s->saved_clock_ns;

    for (int b = 0; b < 32; b++) {
        if (s->irq_set_ns[b] != INT64_MIN) {
            s->irq_set_ns[b] += delta;
        }
    }

    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        ChipsimDmaChannel *ch = &s->ch[n];

        if (ch->phase > CHIPSIM_DMA_WRITE ||
            ch->chunk > CHIPSIM_DMA_MAX_CHUNK) {
            return -EINVAL;
        }
        ch->t_start += delta;
        ch->t_end += delta;
        ch->wake = -1;
        /* The interrupt controller migrates the line levels itself */
        s->irq_level[n] = s->irq_status & s->irq_mask & CSDMA_IRQ_CH_ALL(n);
    }
    rearm_timer(s);
    return 0;
}

static const VMStateDescription vmstate_chipsim_dma_channel = {
    .name = "chipsim-dma/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, ChipsimDmaChannel),
        VMSTATE_UINT32(status, ChipsimDmaChannel),
        VMSTATE_UINT64(desc_head, ChipsimDmaChannel),
        VMSTATE_UINT64(cur_desc, ChipsimDmaChannel),
        VMSTATE_UINT32(bytes_done, ChipsimDmaChannel),
        VMSTATE_UINT32(desc_count, ChipsimDmaChannel),
        VMSTATE_UINT32(phase, ChipsimDmaChannel),
        VMSTATE_INT64(t_start, ChipsimDmaChannel),
        VMSTATE_INT64(t_end, ChipsimDmaChannel),
        VMSTATE_UINT32(burst, ChipsimDmaChannel),
        VMSTATE_UINT64(src, ChipsimDmaChannel),
        VMSTATE_UINT64(dst, ChipsimDmaChannel),
        VMSTATE_UINT64(next, ChipsimDmaChannel),
        VMSTATE_UINT32(len, ChipsimDmaChannel),
        VMSTATE_UINT32(flags, ChipsimDmaChannel),
        VMSTATE_UINT32(pos, ChipsimDmaChannel),
        VMSTATE_UINT32(chunk, ChipsimDmaChannel),
        VMSTATE_UINT8_ARRAY(buf, ChipsimDmaChannel, CHIPSIM_DMA_MAX_CHUNK),
        VMSTATE_UINT32(fault_prng, ChipsimDmaChannel),
        VMSTATE_UINT32(fault_countdown, ChipsimDmaChannel),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_chipsim_dma = {
    .name = TYPE_CHIPSIM_DMA,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = chipsim_dma_pre_save,
    .post_load = chipsim_dma_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(irq_status, ChipsimDmaState),
        VMSTATE_INT64_ARRAY(irq_set_ns, ChipsimDmaState, 32),
        VMSTATE_UINT32(irq_mask, ChipsimDmaState),
        VMSTATE_UINT64(perf_cycles, ChipsimDmaState),
        VMSTATE_UINT64(perf_bytes, ChipsimDmaState),
        VMSTATE_STRUCT_ARRAY(ch, ChipsimDmaState, CSDMA_NUM_CH, 1,
                             vmstate_chipsim_dma_channel, ChipsimDmaChannel),
        VMSTATE_INT64(saved_clock_ns, ChipsimDmaState),
        VMSTATE_END_OF_LIST()
    },
};

/* ------------------------------------------------------------------------ */
/* QOM                                                                      */

/*
 * "next-event-ns" (read-only): QEMU_CLOCK_VIRTUAL time of the model's next
 * timer wake-up, or -1. Test harnesses that drive time explicitly (qtest,
 * qemu/run_vec.py) step the clock to it so they stop exactly on interrupt
 * edges instead of guessing a step size.
 */
static void chipsim_dma_get_next_event(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    ChipsimDmaState *s = CHIPSIM_DMA(obj);
    int64_t t = timer_expire_time_ns(s->timer); /* -1 when not armed */

    visit_type_int64(v, name, &t, errp);
}

static void chipsim_dma_init(Object *obj)
{
    ChipsimDmaState *s = CHIPSIM_DMA(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &chipsim_dma_ops, s,
                          TYPE_CHIPSIM_DMA, CSDMA_REG_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    for (int n = 0; n < CSDMA_NUM_CH; n++) {
        sysbus_init_irq(sbd, &s->irq[n]);
    }
}

static void chipsim_dma_realize(DeviceState *dev, Error **errp)
{
    ChipsimDmaState *s = CHIPSIM_DMA(dev);
    static const char *const kinds[] = {
        [CHIPSIM_DMA_FAULT_NONE] = "none",
        [CHIPSIM_DMA_FAULT_DESC] = "desc",
        [CHIPSIM_DMA_FAULT_SRC] = "src",
        [CHIPSIM_DMA_FAULT_DST] = "dst",
    };
    const char *kind_str = s->fault_kind_str ? s->fault_kind_str : "none";
    int kind = -1;

    if (!s->downstream) {
        error_setg(errp, "chipsim-dma: 'downstream' link not set");
        return;
    }
    for (size_t i = 0; i < ARRAY_SIZE(kinds); i++) {
        if (!strcmp(kind_str, kinds[i])) {
            kind = i;
        }
    }
    if (kind < 0) {
        error_setg(errp, "chipsim-dma: fault-kind must be none, desc, src "
                   "or dst");
        return;
    }
    /* Spec 5: LAT_RD and LAT_WR are at least one cycle */
    if (s->lat_rd < 1 || s->lat_wr < 1) {
        error_setg(errp, "chipsim-dma: lat-rd and lat-wr must be >= 1");
        return;
    }
    if (s->fault_rate > 100) {
        error_setg(errp, "chipsim-dma: fault-rate is a percentage (0..100)");
        return;
    }
    s->fault_kind = kind;

    address_space_init(&s->as, s->downstream, TYPE_CHIPSIM_DMA);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, chipsim_dma_timer_cb, s);
}

static const Property chipsim_dma_properties[] = {
    DEFINE_PROP_LINK("downstream", ChipsimDmaState, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
    /* Bus parameters of spec 5, in bus clock cycles */
    DEFINE_PROP_UINT32("lat-rd", ChipsimDmaState, lat_rd,
                       CSDMA_LAT_RD_DEFAULT),
    DEFINE_PROP_UINT32("lat-wr", ChipsimDmaState, lat_wr,
                       CSDMA_LAT_WR_DEFAULT),
    /* Fault injection (spec 9), off by default */
    DEFINE_PROP_STRING("fault-kind", ChipsimDmaState, fault_kind_str),
    DEFINE_PROP_UINT32("fault-rate", ChipsimDmaState, fault_rate, 0),
    DEFINE_PROP_UINT32("fault-seed", ChipsimDmaState, fault_seed, 1),
};

static void chipsim_dma_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "ChipSim 4-channel descriptor DMA engine";
    dc->realize = chipsim_dma_realize;
    dc->vmsd = &vmstate_chipsim_dma;
    device_class_set_props(dc, chipsim_dma_properties);
    device_class_set_legacy_reset(dc, chipsim_dma_reset);
    object_class_property_add(oc, "next-event-ns", "int64",
                              chipsim_dma_get_next_event, NULL, NULL, NULL);
}

static const TypeInfo chipsim_dma_types[] = {
    {
        .name = TYPE_CHIPSIM_DMA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ChipsimDmaState),
        .instance_init = chipsim_dma_init,
        .class_init = chipsim_dma_class_init,
    },
};

DEFINE_TYPES(chipsim_dma_types)
