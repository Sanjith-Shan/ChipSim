// SPDX-License-Identifier: MIT
// Untimed RAM target for the ChipSim platforms.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <memory>

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_target_socket.h>

namespace chipsim {

// RAM at [base, base + size). Addresses are global (the bus does not translate), so the
// memory checks them itself: any access not fully inside the window gets
// TLM_ADDRESS_ERROR_RESPONSE and touches nothing. That all-or-nothing behaviour is what
// makes a DMA chunk atomic at the target (REGISTERS.md 4.1).
//
// The memory itself takes zero time. Bus and memory latency (LAT_RD, LAT_WR, REGISTERS.md 5)
// are modelled in one place, the Bus, so that LT and AT platforms share this target.
//
// Interfaces:
//   b_transport          LT access, completes in the call
//   nb_transport_fw      AT access, completes in the call (returns TLM_COMPLETED)
//   get_direct_mem_ptr   DMI for the whole window, read/write, zero latency
//   transport_dbg        backdoor for testbenches and the LT engine's abort rollback
class Memory : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<Memory> socket;

    Memory(sc_core::sc_module_name name, std::uint64_t base, std::uint64_t size);

    std::uint64_t base() const { return base_; }
    std::uint64_t size() const { return size_; }

private:
    // Performs the access if it is legal, sets the response status, returns bytes moved.
    unsigned access(tlm::tlm_generic_payload& trans);
    bool contains(std::uint64_t addr, std::uint64_t len) const;

    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay);
    tlm::tlm_sync_enum nb_transport_fw(tlm::tlm_generic_payload& trans,
                                       tlm::tlm_phase& phase, sc_core::sc_time& delay);
    bool get_direct_mem_ptr(tlm::tlm_generic_payload& trans, tlm::tlm_dmi& dmi);
    unsigned transport_dbg(tlm::tlm_generic_payload& trans);

    const std::uint64_t base_;
    const std::uint64_t size_;
    // calloc, not std::vector: the 128 MiB vector-platform RAM is then backed by lazily
    // zeroed pages, so a short test does not pay for touching all of it.
    std::unique_ptr<unsigned char, decltype(&std::free)> store_;
};

}  // namespace chipsim
