// SPDX-License-Identifier: MIT
// Register file and channel state of the ChipSim DMA engine, shared by the LT and AT models.
#pragma once

#include <array>
#include <cstdint>

#include <systemc>

#include "chipsim_dma_regs.h"

namespace chipsim {

// Everything in REGISTERS.md that does not depend on how bus time is modelled:
// the register map (2), what START / ABORT / SOFT_RESET do to it (2.2, 4.2, 4.3, 6), the
// state updates of the chain walk (4.2), interrupt lines (2.1) and the performance
// counters (7). Time stamps come from sc_time_stamp(): the engines call in only at the
// instant the event happens in simulated time.
//
// The core never blocks and owns no SystemC process. It tells the engine about state
// changes through Listener.
class DmaCore {
public:
    struct Listener {
        // Channel `ch` was started, aborted or reset: its epoch changed.
        virtual void on_channel_event(unsigned ch) = 0;
        // SOFT_RESET: engine-wide state (the round-robin pointer) must reset too.
        virtual void on_reset() = 0;
        // IRQ_STATUS or IRQ_MASK changed; the interrupt lines may need a new level.
        virtual void on_irq_change() = 0;

    protected:
        ~Listener() = default;
    };

    explicit DmaCore(Listener& listener);

    // Register window (aligned 32-bit accesses only; the engine checks that).
    std::uint32_t read(std::uint32_t off) const;
    void write(std::uint32_t off, std::uint32_t val);

    bool irq_line(unsigned ch) const;

    // ---- Channel view for the engine's chain walk (4.2) ----
    // Every honoured START, honoured ABORT and reset increments the epoch, so a walk that
    // remembers the epoch it started under can tell that it has been abandoned.
    std::uint64_t epoch(unsigned ch) const { return ch_[ch].epoch; }
    bool busy(unsigned ch) const { return ch_[ch].status & CSDMA_CH_STATUS_BUSY; }
    std::uint64_t head(unsigned ch) const { return ch_[ch].desc; }
    std::uint32_t desc_count(unsigned ch) const { return ch_[ch].desc_count; }
    // log2 of the burst length in beats: BURST values 5..7 behave as 4 (2.2).
    unsigned burst_log2(unsigned ch) const;
    bool desc_irq_all(unsigned ch) const { return ch_[ch].ctrl & CSDMA_CH_CTRL_DESC_IRQ_ALL; }

    void set_cur_desc(unsigned ch, std::uint64_t addr);        // step 2.1
    void chunk_done(unsigned ch, unsigned bytes);               // step 2.6
    void descriptor_done(unsigned ch, bool raise_desc_irq);     // step 2.7
    void finish(unsigned ch);                                   // step 2.8, LAST
    void fail(unsigned ch, unsigned err_code);                  // any failure

private:
    struct Channel {
        std::uint32_t ctrl = 0;   // ENABLE, DESC_IRQ_ALL, BURST (START/ABORT read 0)
        std::uint32_t status = 0;
        std::uint64_t desc = 0;   // CH_DESC_HI:LO
        std::uint64_t cur_desc = 0;
        std::uint32_t bytes_done = 0;
        std::uint32_t desc_count = 0;
        sc_core::sc_time started;  // time of the honoured START, for PERF_CYCLES
        std::uint64_t epoch = 0;   // survives reset: it only ever counts up
    };

    void reset();
    void write_ctrl(unsigned ch, std::uint32_t val);
    void start(unsigned ch);
    // Leaves BUSY with `status` and raises `irq_bit` in IRQ_STATUS.
    void stop(unsigned ch, std::uint32_t status, std::uint32_t irq_bit);
    void raise_irq(std::uint32_t bits);
    void set_irq_status(std::uint32_t val);

    Listener& listener_;
    std::array<Channel, CSDMA_NUM_CH> ch_;
    std::uint32_t irq_status_ = 0;
    std::uint32_t irq_mask_ = 0;
    // 4.4 "set wins over clear": the IRQ_STATUS bits the hardware set at instant
    // irq_set_time_. A W1C at that same instant leaves them set.
    std::uint32_t irq_set_now_ = 0;
    sc_core::sc_time irq_set_time_;
    std::uint64_t perf_cycles_ = 0;
    std::uint64_t perf_bytes_ = 0;
};

}  // namespace chipsim
