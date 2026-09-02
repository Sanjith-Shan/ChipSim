// SPDX-License-Identifier: MIT
#include "dma_core.h"

#include <algorithm>

namespace chipsim {

using sc_core::sc_time;
using sc_core::sc_time_stamp;

namespace {
const sc_time kClkPeriod(CSDMA_CLK_PERIOD_NS, sc_core::SC_NS);
}

DmaCore::DmaCore(Listener& listener) : listener_(listener) {}

unsigned DmaCore::burst_log2(unsigned ch) const {
    const unsigned burst = (ch_[ch].ctrl & CSDMA_CH_CTRL_BURST_MASK) >> CSDMA_CH_CTRL_BURST_SHIFT;
    return std::min(burst, CSDMA_MAX_BURST_LOG2);
}

bool DmaCore::irq_line(unsigned ch) const {
    return irq_status_ & irq_mask_ & CSDMA_IRQ_CH_ALL(ch);
}

std::uint32_t DmaCore::read(std::uint32_t off) const {
    switch (off) {
    case CSDMA_ID:             return CSDMA_ID_VALUE;
    case CSDMA_VERSION:        return CSDMA_VERSION_VALUE;
    case CSDMA_CAPS:           return CSDMA_CAPS_VALUE;
    case CSDMA_IRQ_STATUS:     return irq_status_;
    case CSDMA_IRQ_MASK:       return irq_mask_;
    case CSDMA_PERF_CYCLES_LO: return static_cast<std::uint32_t>(perf_cycles_);
    case CSDMA_PERF_CYCLES_HI: return static_cast<std::uint32_t>(perf_cycles_ >> 32);
    case CSDMA_PERF_BYTES_LO:  return static_cast<std::uint32_t>(perf_bytes_);
    case CSDMA_PERF_BYTES_HI:  return static_cast<std::uint32_t>(perf_bytes_ >> 32);
    default: break;  // SOFT_RESET reads 0; channel registers below
    }
    const std::uint32_t ch_off = off - CSDMA_CH_BASE(0);
    if (off < CSDMA_CH_BASE(0) || ch_off >= CSDMA_NUM_CH * CSDMA_CH_STRIDE)
        return 0;  // RAZ
    const Channel& c = ch_[ch_off / CSDMA_CH_STRIDE];
    switch (ch_off % CSDMA_CH_STRIDE) {
    case CSDMA_CH_CTRL:        return c.ctrl;
    case CSDMA_CH_STATUS:      return c.status;
    case CSDMA_CH_DESC_LO:     return static_cast<std::uint32_t>(c.desc);
    case CSDMA_CH_DESC_HI:     return static_cast<std::uint32_t>(c.desc >> 32);
    case CSDMA_CH_CUR_DESC_LO: return static_cast<std::uint32_t>(c.cur_desc);
    case CSDMA_CH_CUR_DESC_HI: return static_cast<std::uint32_t>(c.cur_desc >> 32);
    case CSDMA_CH_BYTES_DONE:  return c.bytes_done;
    case CSDMA_CH_DESC_COUNT:  return c.desc_count;
    default:                   return 0;
    }
}

void DmaCore::write(std::uint32_t off, std::uint32_t val) {
    switch (off) {
    case CSDMA_SOFT_RESET:
        if (val & CSDMA_SOFT_RESET_RST)
            reset();
        return;
    case CSDMA_IRQ_STATUS: {  // W1C; bits set at this same instant survive (4.4)
        const std::uint32_t just_set = irq_set_time_ == sc_time_stamp() ? irq_set_now_ : 0;
        set_irq_status(irq_status_ & ~(val & CSDMA_IRQ_VALID_MASK & ~just_set));
        return;
    }
    case CSDMA_IRQ_MASK:
        irq_mask_ = val & CSDMA_IRQ_VALID_MASK;
        listener_.on_irq_change();
        return;
    default: break;
    }
    const std::uint32_t ch_off = off - CSDMA_CH_BASE(0);
    if (off < CSDMA_CH_BASE(0) || ch_off >= CSDMA_NUM_CH * CSDMA_CH_STRIDE)
        return;  // WI
    const unsigned ch = ch_off / CSDMA_CH_STRIDE;
    Channel& c = ch_[ch];
    switch (ch_off % CSDMA_CH_STRIDE) {
    case CSDMA_CH_CTRL:
        write_ctrl(ch, val);
        break;
    case CSDMA_CH_DESC_LO:  // ignored while BUSY (2.2)
        if (!busy(ch))
            c.desc = (c.desc & ~std::uint64_t(0xFFFFFFFF)) | val;
        break;
    case CSDMA_CH_DESC_HI:  // bits above ADDR_BITS are RAZ/WI
        if (!busy(ch))
            c.desc = (std::uint64_t(val & CSDMA_CH_DESC_HI_MASK) << 32) | (c.desc & 0xFFFFFFFF);
        break;
    default:  // read-only channel registers
        break;
    }
}

// 2.2: store ENABLE, DESC_IRQ_ALL and BURST first, then evaluate ABORT, then START.
void DmaCore::write_ctrl(unsigned ch, std::uint32_t val) {
    Channel& c = ch_[ch];
    c.ctrl = val & CSDMA_CH_CTRL_RW_MASK;
    if ((val & CSDMA_CH_CTRL_ABORT) && busy(ch)) {
        // 4.3: takes effect at the instant of this write. The engine sees the new epoch
        // and does not count its in-flight chunk. (An ABORT at the instant the chain
        // finished finds BUSY already 0: internal events at an instant come first, 4.4.)
        stop(ch, CSDMA_CH_STATUS_ERROR | (CSDMA_ERR_ABORTED << CSDMA_CH_STATUS_ERR_SHIFT),
             CSDMA_IRQ_ERR(ch));
        ++c.epoch;
        listener_.on_channel_event(ch);
    }
    if ((val & CSDMA_CH_CTRL_START) && (c.ctrl & CSDMA_CH_CTRL_ENABLE) && !busy(ch))
        start(ch);
}

// 4.2 step 1.
void DmaCore::start(unsigned ch) {
    Channel& c = ch_[ch];
    c.status = CSDMA_CH_STATUS_BUSY;  // DONE, ERROR and ERR_CODE clear
    c.bytes_done = 0;
    c.desc_count = 0;
    c.started = sc_time_stamp();
    ++c.epoch;
    listener_.on_channel_event(ch);
}

void DmaCore::stop(unsigned ch, std::uint32_t status, std::uint32_t irq_bit) {
    Channel& c = ch_[ch];
    // 7: the whole number of cycles since START is added when the channel leaves BUSY.
    perf_cycles_ += (sc_time_stamp() - c.started) / kClkPeriod;
    c.status = status;
    raise_irq(irq_bit);
}

void DmaCore::raise_irq(std::uint32_t bits) {
    if (irq_set_time_ != sc_time_stamp()) {
        irq_set_time_ = sc_time_stamp();
        irq_set_now_ = 0;
    }
    irq_set_now_ |= bits;
    set_irq_status(irq_status_ | bits);
}

void DmaCore::set_irq_status(std::uint32_t val) {
    irq_status_ = val;
    listener_.on_irq_change();
}

// 6: every register back to its reset value, every channel stopped.
void DmaCore::reset() {
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch) {
        const std::uint64_t epoch = ch_[ch].epoch;
        ch_[ch] = Channel();
        ch_[ch].epoch = epoch + 1;
    }
    irq_status_ = 0;
    irq_mask_ = 0;
    irq_set_now_ = 0;
    perf_cycles_ = 0;
    perf_bytes_ = 0;
    listener_.on_reset();
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        listener_.on_channel_event(ch);
    listener_.on_irq_change();
}

void DmaCore::set_cur_desc(unsigned ch, std::uint64_t addr) {
    ch_[ch].cur_desc = addr;
}

void DmaCore::chunk_done(unsigned ch, unsigned bytes) {
    ch_[ch].bytes_done += bytes;  // wraps at 2^32 (2.2)
    perf_bytes_ += bytes;
}

void DmaCore::descriptor_done(unsigned ch, bool raise_desc_irq) {
    ++ch_[ch].desc_count;
    if (raise_desc_irq)
        raise_irq(CSDMA_IRQ_DESC(ch));
}

void DmaCore::finish(unsigned ch) {
    stop(ch, CSDMA_CH_STATUS_DONE, CSDMA_IRQ_DONE(ch));
}

void DmaCore::fail(unsigned ch, unsigned err_code) {
    stop(ch, CSDMA_CH_STATUS_ERROR | (err_code << CSDMA_CH_STATUS_ERR_SHIFT), CSDMA_IRQ_ERR(ch));
}

}  // namespace chipsim
