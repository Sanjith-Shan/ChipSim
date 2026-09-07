// SPDX-License-Identifier: MIT
#include "platform.h"

#include <stdexcept>
#include <string>

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;

VecPlatform::VecPlatform(sc_module_name name, const PlatformConfig& cfg)
    : sc_module(name),
      reg_port("reg_port"),
      mem_port("mem_port"),
      ram("ram", CSDMA_VEC_RAM_BASE, CSDMA_VEC_RAM_SIZE),
      bus("bus", cfg.lat_rd, cfg.lat_wr),
      irq("irq", CSDMA_NUM_CH) {
    if (cfg.style == Style::lt) {
        tlm::tlm_global_quantum::instance().set(cfg.quantum);
        auto lt = std::make_unique<DmaLt>("dma", cfg.dmi);
        lt->master.bind(bus.targ_socket);
        dma = std::move(lt);
    } else {
        auto at = std::make_unique<DmaAt>("dma");
        at->master.bind(bus.targ_socket);
        dma = std::move(at);
    }
    mem_port.bind(bus.targ_socket);
    bus.init_socket.bind(ram.socket);
    bus.map(0, CSDMA_VEC_RAM_BASE, CSDMA_VEC_RAM_SIZE);
    reg_port.bind(dma->regs);
    dma->irq.bind(irq);

    SC_METHOD(monitor_irqs);
    for (auto& line : irq)
        sensitive << line;
    dont_initialize();
}

unsigned VecPlatform::irq_lines() const {
    unsigned lines = 0;
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        lines |= unsigned(irq[ch].read()) << ch;
    return lines;
}

void VecPlatform::monitor_irqs() {
    const unsigned lines = irq_lines();
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        if (((lines ^ last_lines_) >> ch) & 1 && on_irq_edge)
            on_irq_edge(ch, (lines >> ch) & 1);
    last_lines_ = lines;
    if (lines & pause_mask)
        sc_pause();
}

// ---------------------------------------------------------------- Testbench

void Testbench::settle() {
    if (sc_get_status() == SC_ELABORATION)
        sc_start(SC_ZERO_TIME);
    // sc_start(t) stops at t before running t's own events; this loop runs them, and
    // every delta cycle they cause.
    while (sc_pending_activity_at_current_time())
        sc_start(SC_ZERO_TIME);
}

void Testbench::reg_access(tlm::tlm_command cmd, std::uint32_t off, std::uint32_t& val) {
    settle();
    unsigned char data[4];
    for (unsigned i = 0; i < 4; ++i)
        data[i] = static_cast<unsigned char>(val >> (8 * i));
    tlm_generic_payload trans;
    trans.set_command(cmd);
    trans.set_address(off);
    trans.set_data_ptr(data);
    trans.set_data_length(4);
    trans.set_streaming_width(4);
    sc_time delay = SC_ZERO_TIME;
    p_.reg_port->b_transport(trans, delay);
    if (!trans.is_response_ok())
        throw std::runtime_error("register access failed at offset " + std::to_string(off));
    val = 0;
    for (unsigned i = 0; i < 4; ++i)
        val |= std::uint32_t(data[i]) << (8 * i);
    settle();
}

std::uint32_t Testbench::read(std::uint32_t off) {
    std::uint32_t val = 0;
    reg_access(tlm::TLM_READ_COMMAND, off, val);
    return val;
}

void Testbench::write(std::uint32_t off, std::uint32_t val) {
    reg_access(tlm::TLM_WRITE_COMMAND, off, val);
}

void Testbench::mem_access(tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf,
                           unsigned len) {
    settle();
    tlm_generic_payload trans;
    trans.set_command(cmd);
    trans.set_address(addr);
    trans.set_data_ptr(buf);
    trans.set_data_length(len);
    trans.set_streaming_width(len);
    if (p_.mem_port->transport_dbg(trans) != len)
        throw std::runtime_error("memory access outside RAM");
}

void Testbench::mem_write(std::uint64_t addr, const std::vector<unsigned char>& bytes) {
    std::vector<unsigned char> copy(bytes);
    mem_access(tlm::TLM_WRITE_COMMAND, addr, copy.data(), static_cast<unsigned>(copy.size()));
}

std::vector<unsigned char> Testbench::mem_read(std::uint64_t addr, unsigned len) {
    std::vector<unsigned char> bytes(len);
    mem_access(tlm::TLM_READ_COMMAND, addr, bytes.data(), len);
    return bytes;
}

void Testbench::advance(const sc_time& dt) {
    settle();
    if (dt > SC_ZERO_TIME)
        sc_start(dt);
    settle();
}

bool Testbench::wait_irq(unsigned mask, const sc_time& timeout) {
    settle();
    if (irq_lines() & mask)
        return true;
    p_.pause_mask = mask;
    if (timeout > SC_ZERO_TIME)
        sc_start(timeout);  // returns early if monitor_irqs pauses
    p_.pause_mask = 0;
    settle();  // a line rising exactly at the deadline still counts
    return irq_lines() & mask;
}

}  // namespace chipsim
