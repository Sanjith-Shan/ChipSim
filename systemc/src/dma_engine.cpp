// SPDX-License-Identifier: MIT
#include "dma_engine.h"

#include <algorithm>

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;

namespace {

std::uint64_t le(const unsigned char* p, unsigned bytes) {
    std::uint64_t v = 0;
    for (unsigned i = bytes; i-- > 0;)
        v = (v << 8) | p[i];
    return v;
}

}  // namespace

DmaEngine::DmaEngine(sc_module_name name)
    : sc_module(name), regs("regs"), irq("irq", CSDMA_NUM_CH), core_(*this) {
    regs.register_b_transport(this, &DmaEngine::b_transport);

    SC_METHOD(drive_irqs);
    sensitive << irq_ev_;
    dont_initialize();

    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        sc_spawn([this, ch] { channel_thread(ch); },
                 sc_gen_unique_name(("ch" + std::to_string(ch)).c_str()));
}

// ---------------------------------------------------------------- register window

void DmaEngine::b_transport(tlm_generic_payload& trans, sc_time&) {
    const std::uint64_t addr = trans.get_address();
    if (trans.get_data_length() != 4 || trans.get_streaming_width() != 4 || addr % 4 ||
        trans.get_byte_enable_ptr()) {
        trans.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        return;
    }
    if (addr >= CSDMA_REG_SIZE) {
        trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
        return;
    }
    unsigned char* data = trans.get_data_ptr();
    const std::uint32_t off = static_cast<std::uint32_t>(addr);
    if (trans.is_write()) {
        core_.write(off, static_cast<std::uint32_t>(le(data, 4)));
    } else if (trans.is_read()) {
        const std::uint32_t v = core_.read(off);
        for (unsigned i = 0; i < 4; ++i)
            data[i] = static_cast<unsigned char>(v >> (8 * i));  // little-endian (1)
    }
    trans.set_response_status(tlm::TLM_OK_RESPONSE);
}

// ---------------------------------------------------------------- core listener

void DmaEngine::on_channel_event(unsigned ch) {
    // Delta notification: the channel thread reacts at this same instant, and the call
    // is legal from outside a process (a testbench driving registers between sc_start
    // calls).
    wake_[ch].notify(SC_ZERO_TIME);
}

void DmaEngine::on_reset() {
    reset_style();
}

void DmaEngine::on_irq_change() {
    irq_ev_.notify(SC_ZERO_TIME);
}

void DmaEngine::drive_irqs() {
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        irq[ch].write(core_.irq_line(ch));
}

// ---------------------------------------------------------------- chain walk

bool DmaEngine::sleep_until(unsigned ch, const sc_time& deadline) {
    while (!stale(ch) && sc_time_stamp() < deadline)
        wait(deadline - sc_time_stamp(), wake_[ch]);
    return !stale(ch);
}

void DmaEngine::channel_thread(unsigned ch) {
    for (;;) {
        while (!core_.busy(ch) || !stale(ch))
            wait(wake_[ch]);
        run_epoch_[ch] = core_.epoch(ch);
        begin_run(ch);
        walk_chain(ch);
    }
}

void DmaEngine::fail(unsigned ch, unsigned err_code) {
    if (sync(ch))
        core_.fail(ch, err_code);
}

// REGISTERS.md 4.2 step 2, timed as in 5.1.
void DmaEngine::walk_chain(unsigned ch) {
    std::uint64_t cur = core_.head(ch);
    for (;;) {
        core_.set_cur_desc(ch, cur);
        // CHAIN_LEN and DESC_ALIGN are detected at the instant the fetch would begin.
        if (core_.desc_count(ch) >= CSDMA_MAX_CHAIN)
            return fail(ch, CSDMA_ERR_CHAIN_LEN);
        if (cur % CSDMA_DESC_ALIGN)
            return fail(ch, CSDMA_ERR_DESC_ALIGN);

        // The fetch latches the whole descriptor (and BURST) before any data moves.
        const unsigned burst_log2 = core_.burst_log2(ch);
        unsigned char raw[CSDMA_DESC_SIZE];
        switch (bus_read(ch, cur, raw, CSDMA_DESC_SIZE)) {
        case BusResult::stale: return;
        case BusResult::error: return fail(ch, CSDMA_ERR_DESC_BUSERR);
        case BusResult::ok: break;
        }
        const Descriptor d{le(raw + CSDMA_DESC_SRC, 8), le(raw + CSDMA_DESC_DST, 8),
                           le(raw + CSDMA_DESC_NEXT, 8),
                           static_cast<std::uint32_t>(le(raw + CSDMA_DESC_LEN, 4)),
                           static_cast<std::uint32_t>(le(raw + CSDMA_DESC_FLAGS, 4))};

        if (!elapse(ch, CSDMA_T_DEC))
            return;
        if (d.len == 0)  // ZERO_LEN wins over ADDR_ALIGN
            return fail(ch, CSDMA_ERR_ZERO_LEN);
        if (d.src % CSDMA_ADDR_ALIGN || d.dst % CSDMA_ADDR_ALIGN)
            return fail(ch, CSDMA_ERR_ADDR_ALIGN);

        if (!copy(ch, d, burst_log2))
            return;

        const bool last = d.flags & CSDMA_DESC_F_LAST;
        const bool desc_irq = (d.flags & CSDMA_DESC_F_IRQ) || core_.desc_irq_all(ch);
        if ((last || desc_irq) && !sync(ch))
            return;
        // DESC[n] and DONE[n] are raised at the same instant when the chain ends here.
        core_.descriptor_done(ch, desc_irq);
        if (last)
            return core_.finish(ch);
        cur = d.next;
    }
}

// 4.1: chunk by chunk; each chunk is one read burst then one write burst. Returns false
// when the walk must stop (failure reported, or run abandoned).
bool DmaEngine::copy(unsigned ch, const Descriptor& d, unsigned burst_log2) {
    const std::uint64_t max_chunk = std::uint64_t(CSDMA_BUS_BYTES) << burst_log2;
    unsigned char buf[CSDMA_BUS_BYTES << CSDMA_MAX_BURST_LOG2];
    std::uint64_t s = d.src, dst = d.dst, rem = d.len;
    while (rem) {
        const unsigned n = static_cast<unsigned>(
            std::min({max_chunk, rem, CSDMA_PAGE_SIZE - s % CSDMA_PAGE_SIZE,
                      CSDMA_PAGE_SIZE - dst % CSDMA_PAGE_SIZE}));
        // All n source bytes are read before anything is written, so overlapping
        // ranges behave as this forward chunk-by-chunk rule says.
        switch (bus_read(ch, s, buf, n)) {
        case BusResult::stale: return false;
        case BusResult::error: fail(ch, CSDMA_ERR_SRC_BUSERR); return false;
        case BusResult::ok: break;
        }
        switch (bus_write(ch, dst, buf, n)) {
        case BusResult::stale: return false;
        case BusResult::error: fail(ch, CSDMA_ERR_DST_BUSERR); return false;
        case BusResult::ok: break;
        }
        core_.chunk_done(ch, n);  // the chunk completes at the end of its write burst
        s += n;
        dst += n;
        rem -= n;
    }
    return true;
}

}  // namespace chipsim
