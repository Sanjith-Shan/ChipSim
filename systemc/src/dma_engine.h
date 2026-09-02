// SPDX-License-Identifier: MIT
// DMA engine: register window, interrupt outputs and the chain walk, shared by both
// coding styles. DmaLt and DmaAt supply the bus-master side.
#pragma once

#include <array>
#include <cstdint>

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_target_socket.h>

#include "dma_core.h"

namespace chipsim {

class DmaEngine : public sc_core::sc_module, private DmaCore::Listener {
public:
    // Register window (REGISTERS.md 2). Aligned 32-bit accesses only; anything else gets an
    // error response (1). Accesses take effect at the current simulation time: an
    // initiator running ahead with a local time offset must synchronise before it touches
    // this side-effecting target.
    tlm_utils::simple_target_socket<DmaEngine> regs;
    // One level-sensitive interrupt line per channel (2.1).
    sc_core::sc_vector<sc_core::sc_out<bool>> irq;

    virtual const char* style() const = 0;  // "lt" or "at"

protected:
    explicit DmaEngine(sc_core::sc_module_name name);

    enum class BusResult { ok, error, stale };

    // ---- What a coding style provides ----
    // One burst on the bus master port. Return after the burst's simulated time has been
    // accounted for, with `stale` if the channel's run was abandoned meanwhile (ABORT or
    // SOFT_RESET). 4.3 lets a stale write leave its destination bytes old or new; both
    // styles leave memory as it was.
    virtual BusResult bus_read(unsigned ch, std::uint64_t addr, unsigned char* buf,
                               unsigned len) = 0;
    virtual BusResult bus_write(unsigned ch, std::uint64_t addr, unsigned char* buf,
                                unsigned len) = 0;
    // Let `cycles` of engine-internal time pass (T_DEC). False if the run went stale.
    virtual bool elapse(unsigned ch, unsigned cycles) = 0;
    // Called before every change of IRQ_STATUS and every exit from BUSY: bring this
    // channel's time up to date so the change happens at its exact instant. False if
    // the run went stale.
    virtual bool sync(unsigned ch) = 0;
    // Hooks: a new run starts on `ch`; SOFT_RESET reset engine-wide state.
    virtual void begin_run(unsigned) {}
    virtual void reset_style() {}

    // ---- Helpers for the styles ----
    bool stale(unsigned ch) const { return core_.epoch(ch) != run_epoch_[ch]; }
    // Notified whenever something the channel's thread may be waiting for happens:
    // START, ABORT, SOFT_RESET, and the style's own bus events.
    sc_core::sc_event& wake(unsigned ch) { return wake_[ch]; }
    // Waits until `deadline` or until the run goes stale. False if stale.
    bool sleep_until(unsigned ch, const sc_core::sc_time& deadline);

private:
    struct Descriptor {
        std::uint64_t src, dst, next;
        std::uint32_t len, flags;
    };

    // DmaCore::Listener
    void on_channel_event(unsigned ch) override;
    void on_reset() override;
    void on_irq_change() override;

    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay);
    void drive_irqs();
    void channel_thread(unsigned ch);
    void walk_chain(unsigned ch);
    bool copy(unsigned ch, const Descriptor& d, unsigned burst_log2);
    void fail(unsigned ch, unsigned err_code);

    DmaCore core_;
    std::array<sc_core::sc_event, CSDMA_NUM_CH> wake_;
    std::array<std::uint64_t, CSDMA_NUM_CH> run_epoch_{};  // epoch the current walk serves
    sc_core::sc_event irq_ev_;
};

}  // namespace chipsim
