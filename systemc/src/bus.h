// SPDX-License-Identifier: MIT
// System bus: address decode, burst timing, and (AT) bus occupancy with round-robin
// arbitration between initiator ports.
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <vector>

#include <systemc>
#include <tlm>
#include <tlm_utils/multi_passthrough_initiator_socket.h>
#include <tlm_utils/multi_passthrough_target_socket.h>
#include <tlm_utils/peq_with_cb_and_phase.h>

#include "chipsim_dma_regs.h"

namespace chipsim {

// Ignorable extended phase (IEEE 1666-2011, 14.x "ignorable phases"): an initiator sends it
// on the forward path to withdraw a request it no longer wants. The Bus answers with
// TLM_COMPLETED: the transaction is over for the initiator and its data never reaches the
// target. A request still waiting for the bus leaves the queue, and so does a burst granted
// at this very instant (it has not used a single cycle of the bus). A burst already on the
// bus cannot be recalled (REGISTERS.md 5.2 "Leftover bursts"): it keeps holding the bus until
// its last beat, and the next grant waits for it. The DMA engine sends this for ABORT and
// SOFT_RESET (4.3, 6). A component that does not know the phase may ignore it.
DECLARE_EXTENDED_PHASE(CANCEL_REQ);

const sc_core::sc_time kClk(CSDMA_CLK_PERIOD_NS, sc_core::SC_NS);

// Beats a burst of `len` bytes at `addr` occupies on the 8-byte data bus.
inline unsigned bus_beats(std::uint64_t addr, unsigned len) {
    return static_cast<unsigned>((addr % CSDMA_BUS_BYTES + len + CSDMA_BUS_BYTES - 1) /
                                 CSDMA_BUS_BYTES);
}

// The Bus owns all bus and memory timing of REGISTERS.md 5:
//   read burst of b beats:  LAT_RD + b cycles,   write burst: LAT_WR + b cycles.
//
// LT (b_transport): the cost is added to the annotated delay and the call returns at
//   once. No occupancy is modelled, so two LT masters never delay each other (5.2: "SystemC
//   LT: reference timing per channel, no contention").
// AT (nb_transport, 4-phase base protocol): one burst holds the bus from grant to last
//   beat. BEGIN_REQ is accepted (END_REQ) when the bus grants it; the data access to the
//   target happens at the last beat, then BEGIN_RESP goes back. Waiting requests from
//   different initiator ports are granted round-robin.
// DMI: forwarded to the target; the bus adds its own latency so that an LT master using
//   the pointer can annotate the same time a b_transport would have cost. DMI pointers
//   are invalidated whenever that latency changes (set_latency).
//
// Unmapped addresses (and accesses straddling a mapping) get TLM_ADDRESS_ERROR_RESPONSE,
// after the same burst time as a good access: a bus error is detected at the end of the
// burst (REGISTERS.md 5.1 failure table).
class Bus : public sc_core::sc_module {
public:
    tlm_utils::multi_passthrough_target_socket<Bus> targ_socket;     // initiators bind here
    tlm_utils::multi_passthrough_initiator_socket<Bus> init_socket;  // bound to targets

    Bus(sc_core::sc_module_name name, unsigned lat_rd, unsigned lat_wr);  // both >= 1

    // Routes [base, base + size) to the target bound as init_socket[target_port].
    void map(unsigned target_port, std::uint64_t base, std::uint64_t size);

    // Changes LAT_RD / LAT_WR (both >= 1, else std::invalid_argument). Call only while no
    // burst is in flight.
    void set_latency(unsigned lat_rd, unsigned lat_wr);

    sc_core::sc_time burst_time(const tlm::tlm_generic_payload& trans) const;

private:
    struct Range {
        std::uint64_t base, size;
        unsigned port;
    };
    // Life of an AT transaction inside the bus.
    enum class Stage { in_peq, cancelled_in_peq, queued, active, leftover, responding };
    struct Txn {
        unsigned port;
        Stage stage;
    };

    static void check_latency(unsigned lat_rd, unsigned lat_wr);
    void end_of_elaboration() override;
    const Range* decode(std::uint64_t addr, std::uint64_t len) const;

    // Forward path (from initiators)
    void b_transport(int port, tlm::tlm_generic_payload& trans, sc_core::sc_time& delay);
    tlm::tlm_sync_enum nb_transport_fw(int port, tlm::tlm_generic_payload& trans,
                                       tlm::tlm_phase& phase, sc_core::sc_time& delay);
    bool get_direct_mem_ptr(int port, tlm::tlm_generic_payload& trans, tlm::tlm_dmi& dmi);
    unsigned transport_dbg(int port, tlm::tlm_generic_payload& trans);
    // Backward path (from targets)
    tlm::tlm_sync_enum nb_transport_bw(int port, tlm::tlm_generic_payload& trans,
                                       tlm::tlm_phase& phase, sc_core::sc_time& delay);
    void invalidate_direct_mem_ptr(int port, sc_dt::uint64 start, sc_dt::uint64 end);

    // AT machinery
    void peq_cb(tlm::tlm_generic_payload& trans, const tlm::tlm_phase& phase);
    void try_grant();
    void burst_end();
    void cancel(tlm::tlm_generic_payload& trans);
    void forget(tlm::tlm_generic_payload& trans);

    unsigned lat_rd_, lat_wr_;
    std::vector<Range> map_;

    tlm_utils::peq_with_cb_and_phase<Bus> peq_;
    std::map<tlm::tlm_generic_payload*, Txn> txns_;  // every AT transaction the bus holds
    std::vector<std::deque<tlm::tlm_generic_payload*>> waiting_;  // per initiator port
    unsigned rr_next_ = 0;  // initiator port with the highest priority at the next grant
    tlm::tlm_generic_payload* active_ = nullptr;  // burst holding the bus
    sc_core::sc_time active_since_;               // when it was granted
    sc_core::sc_event burst_end_ev_;
};

}  // namespace chipsim
