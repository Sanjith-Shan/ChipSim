// SPDX-License-Identifier: MIT
#include "memory.h"

#include <cstring>
#include <new>

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;

Memory::Memory(sc_module_name name, std::uint64_t base, std::uint64_t size)
    : sc_module(name),
      socket("socket"),
      base_(base),
      size_(size),
      store_(static_cast<unsigned char*>(std::calloc(size, 1)), &std::free) {
    if (!store_)
        throw std::bad_alloc();
    socket.register_b_transport(this, &Memory::b_transport);
    socket.register_nb_transport_fw(this, &Memory::nb_transport_fw);
    socket.register_get_direct_mem_ptr(this, &Memory::get_direct_mem_ptr);
    socket.register_transport_dbg(this, &Memory::transport_dbg);
}

bool Memory::contains(std::uint64_t addr, std::uint64_t len) const {
    // Written so that nothing overflows, even for addresses near 2^64.
    return addr >= base_ && addr - base_ <= size_ && len <= size_ - (addr - base_);
}

unsigned Memory::access(tlm_generic_payload& trans) {
    const std::uint64_t addr = trans.get_address();
    const unsigned len = trans.get_data_length();
    if (trans.get_byte_enable_ptr()) {
        trans.set_response_status(tlm::TLM_BYTE_ENABLE_ERROR_RESPONSE);
        return 0;
    }
    if (trans.get_streaming_width() < len) {
        trans.set_response_status(tlm::TLM_BURST_ERROR_RESPONSE);
        return 0;
    }
    if (!contains(addr, len)) {
        trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
        return 0;
    }
    unsigned char* mem = store_.get() + (addr - base_);
    if (trans.is_read())
        std::memcpy(trans.get_data_ptr(), mem, len);
    else if (trans.is_write())
        std::memcpy(mem, trans.get_data_ptr(), len);
    trans.set_response_status(tlm::TLM_OK_RESPONSE);
    return len;
}

void Memory::b_transport(tlm_generic_payload& trans, sc_time&) {
    if (access(trans))
        trans.set_dmi_allowed(true);
}

tlm::tlm_sync_enum Memory::nb_transport_fw(tlm_generic_payload& trans, tlm::tlm_phase& phase,
                                           sc_time&) {
    // The only phase an AT initiator sends to a target that completes at once is
    // BEGIN_REQ: returning TLM_COMPLETED ends the transaction in this call.
    if (phase != tlm::BEGIN_REQ)
        SC_REPORT_FATAL(name(), "unexpected phase on nb_transport_fw");
    access(trans);
    return tlm::TLM_COMPLETED;
}

bool Memory::get_direct_mem_ptr(tlm_generic_payload& trans, tlm::tlm_dmi& dmi) {
    if (!contains(trans.get_address(), 1))
        return false;  // dmi keeps its default "whole address space, no access" range
    dmi.set_dmi_ptr(store_.get());
    dmi.set_start_address(base_);
    dmi.set_end_address(base_ + size_ - 1);
    dmi.allow_read_write();
    dmi.set_read_latency(SC_ZERO_TIME);
    dmi.set_write_latency(SC_ZERO_TIME);
    return true;
}

unsigned Memory::transport_dbg(tlm_generic_payload& trans) {
    return access(trans);
}

}  // namespace chipsim
