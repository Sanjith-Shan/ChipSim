// SPDX-License-Identifier: MIT
// Approximately-timed DMA engine: non-blocking transport, 4-phase base protocol,
// round-robin arbitration of the channels for the single bus master port.
#pragma once

#include <array>
#include <functional>

#include <tlm_utils/peq_with_cb_and_phase.h>
#include <tlm_utils/simple_initiator_socket.h>

#include "dma_engine.h"
#include "payload_pool.h"

namespace chipsim {

// Each burst is a real AT transaction: BEGIN_REQ when the channel owns the master port,
// END_REQ when the bus grants it, BEGIN_RESP at its last beat, END_RESP from us.
// Phases arriving on the backward path go through a payload event queue, so they take
// effect at their annotated time.
//
// REGISTERS.md 5.2: the four channels share one master port; the engine allows one burst
// on it at a time and grants it round-robin, starting from channel 0 after reset.
// Decode (T_DEC) does not need the port. With one channel busy nothing ever waits, and
// the timing is the reference timing of 5.1.
//
// Arbitration is done once all activity at the current instant has settled, so every
// channel that wants the port at time t competes, whatever delta cycle it asked in; a
// request raised later in the same instant (by a START write) can still take back a grant
// made at that instant (preempt_same_instant_grant).
class DmaAt : public DmaEngine {
public:
    tlm_utils::simple_initiator_socket<DmaAt> master;

    // One burst as seen on the master port, for tests and traces.
    struct Burst {
        unsigned ch;
        bool write;
        std::uint64_t addr;
        unsigned len;
        sc_core::sc_time begin, end;  // bus grant (END_REQ), response (or cancel) seen
        bool cancelled;
    };
    using BurstObserver = std::function<void(const Burst&)>;

    explicit DmaAt(sc_core::sc_module_name name);

    const char* style() const override { return "at"; }
    void observe_bursts(BurstObserver observer) { observer_ = std::move(observer); }

private:
    BusResult bus_read(unsigned ch, std::uint64_t addr, unsigned char* buf,
                       unsigned len) override;
    BusResult bus_write(unsigned ch, std::uint64_t addr, unsigned char* buf,
                        unsigned len) override;
    bool elapse(unsigned ch, unsigned cycles) override;
    bool sync(unsigned ch) override;
    void reset_style() override;

    BusResult burst(unsigned ch, tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf,
                    unsigned len);
    bool acquire_port(unsigned ch);
    void preempt_same_instant_grant(unsigned ch);
    void release_port(unsigned ch);
    void arbitrate();

    tlm::tlm_sync_enum nb_transport_bw(tlm::tlm_generic_payload& trans, tlm::tlm_phase& phase,
                                       sc_core::sc_time& delay);
    void peq_cb(tlm::tlm_generic_payload& trans, const tlm::tlm_phase& phase);

    PayloadPool pool_;
    tlm_utils::peq_with_cb_and_phase<DmaAt> peq_;

    // Port arbiter
    std::array<bool, CSDMA_NUM_CH> wants_port_{};
    int port_owner_ = -1;
    unsigned rr_next_ = 0;  // channel with the highest priority at the next grant
    sc_core::sc_time port_granted_at_;  // when port_owner_ got the port
    unsigned rr_at_grant_ = 0;          // rr_next_ before that grant
    std::array<bool, CSDMA_NUM_CH> preempted_{};  // grant taken back at its own instant
    sc_core::sc_event arbitrate_ev_;

    // The burst on the port (at most one)
    tlm::tlm_generic_payload* in_flight_ = nullptr;
    sc_core::sc_time granted_;  // when the bus accepted it (END_REQ)
    bool responded_ = false;

    BurstObserver observer_;
};

}  // namespace chipsim
