// SPDX-License-Identifier: MIT
// The vector platform (REGISTERS.md 8) and a testbench that drives it from sc_main.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>

#include "bus.h"
#include "dma_at.h"
#include "dma_lt.h"
#include "memory.h"

namespace chipsim {

enum class Style { lt, at };

struct PlatformConfig {
    Style style = Style::lt;
    unsigned lat_rd = CSDMA_LAT_RD_DEFAULT;
    unsigned lat_wr = CSDMA_LAT_WR_DEFAULT;
    // LT only: the global quantum. One bus clock, the default, keeps every observable
    // exact (systemc/README.md).
    sc_core::sc_time quantum = kClk;
    bool dmi = true;  // LT only
};

// RAM at 0x4000_0000 (128 MiB); every other address is a bus error for the DMA master.
//
//            reg_port ──> dma.regs
//   dma.master ──┐
//                 ├──> bus ──> ram
//   mem_port ────┘          (debug access only)
class VecPlatform : public sc_core::sc_module {
public:
    tlm_utils::simple_initiator_socket<VecPlatform> reg_port;  // testbench -> registers
    tlm_utils::simple_initiator_socket<VecPlatform> mem_port;  // testbench -> memory (debug)
    Memory ram;
    Bus bus;
    std::unique_ptr<DmaEngine> dma;
    sc_core::sc_vector<sc_core::sc_signal<bool>> irq;

    VecPlatform(sc_core::sc_module_name name, const PlatformConfig& cfg);

    DmaAt* dma_at() { return dynamic_cast<DmaAt*>(dma.get()); }
    unsigned irq_lines() const;  // bit n = irq line of channel n

    // Edge callback, called from inside the simulation at the edge's instant.
    std::function<void(unsigned ch, bool level)> on_irq_edge;
    // While non-zero, a rising line in this mask pauses the simulation (sc_pause).
    unsigned pause_mask = 0;

private:
    void monitor_irqs();
    unsigned last_lines_ = 0;
};

// Drives one or more platforms from sc_main, between sc_start calls. Register and memory
// accesses take zero simulated time; after each one, and after each time advance, the
// testbench lets every process with activity left at the current instant run, so an
// access at time t sees all of the hardware's own events at t (for example a chunk that
// completes at exactly t) and the zero-time effects of earlier accesses at t.
class Testbench {
public:
    explicit Testbench(VecPlatform& p) : p_(p) {}

    std::uint32_t read(std::uint32_t off);
    void write(std::uint32_t off, std::uint32_t val);
    void mem_write(std::uint64_t addr, const std::vector<unsigned char>& bytes);
    std::vector<unsigned char> mem_read(std::uint64_t addr, unsigned len);

    void advance(const sc_core::sc_time& dt);
    // Runs until a line in `mask` is high or `timeout` has passed. True if a line is high.
    bool wait_irq(unsigned mask, const sc_core::sc_time& timeout);

    unsigned irq_lines() const { return p_.irq_lines(); }
    void on_irq_edge(std::function<void(unsigned ch, bool level)> cb) {
        p_.on_irq_edge = std::move(cb);
    }
    static sc_core::sc_time now() { return sc_core::sc_time_stamp(); }
    // Runs all activity left at the current instant. Starts the simulation if needed.
    static void settle();

private:
    void reg_access(tlm::tlm_command cmd, std::uint32_t off, std::uint32_t& val);
    void mem_access(tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf, unsigned len);

    VecPlatform& p_;
};

}  // namespace chipsim
