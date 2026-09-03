// SPDX-License-Identifier: MIT
// Loosely-timed DMA engine: blocking transport, temporal decoupling, DMI.
#pragma once

#include <array>
#include <vector>

#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/tlm_quantumkeeper.h>

#include "dma_engine.h"

namespace chipsim {

// Each channel thread runs ahead of simulated time with its own tlm_quantumkeeper and
// only yields (wait) when its local time offset reaches the global quantum, or before
// an observable event (IRQ_STATUS change, leaving BUSY), which is always made at its exact
// instant. See systemc/README.md for what a larger quantum trades away.
//
// Data goes through DMI when the bus grants it (the vector-platform RAM), through
// b_transport otherwise (unmapped addresses, which end in a bus error). Both paths annotate
// the same time: LAT + beats cycles per burst (REGISTERS.md 5.1).
//
// Memory is written when a write burst is issued, which may be before the burst's end time.
// REGISTERS.md 4.3 allows an aborted in-flight chunk to leave its destination bytes old or
// new; this model guarantees old (as the AT model does), so the two styles agree. The
// engine saves the destination bytes first (debug transport, which takes no simulated
// time) and puts them back if the run is abandoned before the burst ends.
class DmaLt : public DmaEngine {
public:
    tlm_utils::simple_initiator_socket<DmaLt> master;

    DmaLt(sc_core::sc_module_name name, bool use_dmi);

    const char* style() const override { return "lt"; }

private:
    BusResult bus_read(unsigned ch, std::uint64_t addr, unsigned char* buf,
                       unsigned len) override;
    BusResult bus_write(unsigned ch, std::uint64_t addr, unsigned char* buf,
                        unsigned len) override;
    bool elapse(unsigned ch, unsigned cycles) override;
    bool sync(unsigned ch) override;
    void begin_run(unsigned ch) override;

    // Moves the data and adds the burst's time to the channel's local time.
    bool transport(unsigned ch, tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf,
                   unsigned len);
    bool sync_if_needed(unsigned ch);
    unsigned debug(tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf, unsigned len);
    void invalidate_direct_mem_ptr(sc_dt::uint64 start, sc_dt::uint64 end);

    const bool use_dmi_;
    std::array<tlm_utils::tlm_quantumkeeper, CSDMA_NUM_CH> qk_;
    tlm::tlm_dmi dmi_;
    bool dmi_valid_ = false;
    std::array<std::vector<unsigned char>, CSDMA_NUM_CH> undo_;  // pre-image of a write
};

}  // namespace chipsim
