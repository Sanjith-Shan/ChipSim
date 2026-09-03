// SPDX-License-Identifier: MIT
#include "dma_lt.h"

#include <cstring>

#include "bus.h"

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;

DmaLt::DmaLt(sc_module_name name, bool use_dmi)
    : DmaEngine(name), master("master"), use_dmi_(use_dmi) {
    master.register_invalidate_direct_mem_ptr(this, &DmaLt::invalidate_direct_mem_ptr);
}

void DmaLt::begin_run(unsigned ch) {
    qk_[ch].reset();
}

bool DmaLt::transport(unsigned ch, tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf,
                      unsigned len) {
    const bool is_write = cmd == tlm::TLM_WRITE_COMMAND;
    if (dmi_valid_ && addr >= dmi_.get_start_address() && addr <= dmi_.get_end_address() &&
        len - 1 <= dmi_.get_end_address() - addr &&
        (is_write ? dmi_.is_write_allowed() : dmi_.is_read_allowed())) {
        unsigned char* mem = dmi_.get_dmi_ptr() + (addr - dmi_.get_start_address());
        if (is_write)
            std::memcpy(mem, buf, len);
        else
            std::memcpy(buf, mem, len);
        // Per-access DMI latency covers one beat (see Bus::get_direct_mem_ptr).
        const sc_time latency = is_write ? dmi_.get_write_latency() : dmi_.get_read_latency();
        qk_[ch].inc(latency + (bus_beats(addr, len) - 1) * kClk);
        return true;
    }

    tlm_generic_payload trans;
    trans.set_command(cmd);
    trans.set_address(addr);
    trans.set_data_ptr(buf);
    trans.set_data_length(len);
    trans.set_streaming_width(len);
    trans.set_byte_enable_ptr(nullptr);
    trans.set_dmi_allowed(false);
    trans.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
    sc_time delay = qk_[ch].get_local_time();
    master->b_transport(trans, delay);
    qk_[ch].set(delay);

    if (use_dmi_ && trans.is_dmi_allowed() && !dmi_valid_) {
        tlm_generic_payload req;
        req.set_command(tlm::TLM_READ_COMMAND);
        req.set_address(addr);
        dmi_.init();
        dmi_valid_ = master->get_direct_mem_ptr(req, dmi_);
    }
    return trans.is_response_ok();
}

DmaEngine::BusResult DmaLt::bus_read(unsigned ch, std::uint64_t addr, unsigned char* buf,
                                     unsigned len) {
    const bool ok = transport(ch, tlm::TLM_READ_COMMAND, addr, buf, len);
    if (!sync_if_needed(ch))
        return BusResult::stale;
    return ok ? BusResult::ok : BusResult::error;
}

DmaEngine::BusResult DmaLt::bus_write(unsigned ch, std::uint64_t addr, unsigned char* buf,
                                      unsigned len) {
    std::vector<unsigned char>& undo = undo_[ch];
    undo.resize(len);
    const bool have_undo = debug(tlm::TLM_READ_COMMAND, addr, undo.data(), len) == len;

    const bool ok = transport(ch, tlm::TLM_WRITE_COMMAND, addr, buf, len);
    if (!sync_if_needed(ch)) {
        // Abandoned before the burst's end: the in-flight chunk is undone (see dma_lt.h).
        if (ok && have_undo)
            debug(tlm::TLM_WRITE_COMMAND, addr, undo.data(), len);
        return BusResult::stale;
    }
    return ok ? BusResult::ok : BusResult::error;
}

bool DmaLt::elapse(unsigned ch, unsigned cycles) {
    qk_[ch].inc(cycles * kClk);
    return sync_if_needed(ch);
}

bool DmaLt::sync_if_needed(unsigned ch) {
    return qk_[ch].need_sync() ? sync(ch) : !stale(ch);
}

// tlm_quantumkeeper::sync() is a plain wait(local time). This one also wakes on ABORT
// and SOFT_RESET, so an abandoned run stops at the instant of the register write.
bool DmaLt::sync(unsigned ch) {
    const bool ok = sleep_until(ch, sc_time_stamp() + qk_[ch].get_local_time());
    qk_[ch].reset();
    return ok;
}

unsigned DmaLt::debug(tlm::tlm_command cmd, std::uint64_t addr, unsigned char* buf,
                      unsigned len) {
    tlm_generic_payload trans;
    trans.set_command(cmd);
    trans.set_address(addr);
    trans.set_data_ptr(buf);
    trans.set_data_length(len);
    trans.set_streaming_width(len);
    return master->transport_dbg(trans);
}

void DmaLt::invalidate_direct_mem_ptr(sc_dt::uint64 start, sc_dt::uint64 end) {
    if (dmi_valid_ && start <= dmi_.get_end_address() && end >= dmi_.get_start_address())
        dmi_valid_ = false;
}

}  // namespace chipsim
