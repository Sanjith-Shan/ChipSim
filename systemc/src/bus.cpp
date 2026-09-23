// SPDX-License-Identifier: MIT
#include "bus.h"

#include <stdexcept>

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;
using tlm::tlm_phase;
using tlm::tlm_sync_enum;

Bus::Bus(sc_module_name name, unsigned lat_rd, unsigned lat_wr)
    : sc_module(name),
      targ_socket("targ_socket"),
      init_socket("init_socket"),
      lat_rd_(lat_rd),
      lat_wr_(lat_wr),
      peq_(this, &Bus::peq_cb) {
    check_latency(lat_rd, lat_wr);
    targ_socket.register_b_transport(this, &Bus::b_transport);
    targ_socket.register_nb_transport_fw(this, &Bus::nb_transport_fw);
    targ_socket.register_get_direct_mem_ptr(this, &Bus::get_direct_mem_ptr);
    targ_socket.register_transport_dbg(this, &Bus::transport_dbg);
    init_socket.register_nb_transport_bw(this, &Bus::nb_transport_bw);
    init_socket.register_invalidate_direct_mem_ptr(this, &Bus::invalidate_direct_mem_ptr);

    SC_METHOD(burst_end);
    sensitive << burst_end_ev_;
    dont_initialize();
}

void Bus::end_of_elaboration() {
    waiting_.resize(targ_socket.size());
}

void Bus::map(unsigned target_port, std::uint64_t base, std::uint64_t size) {
    map_.push_back({base, size, target_port});
}

void Bus::check_latency(unsigned lat_rd, unsigned lat_wr) {
    if (lat_rd < 1 || lat_wr < 1)  // REGISTERS.md 5
        throw std::invalid_argument("LAT_RD and LAT_WR must be >= 1");
}

void Bus::set_latency(unsigned lat_rd, unsigned lat_wr) {
    check_latency(lat_rd, lat_wr);
    lat_rd_ = lat_rd;
    lat_wr_ = lat_wr;
    // Every DMI grant carries the latency the bus had when it was given out. The pointers
    // themselves are still valid, but a master would keep annotating the old timing, so
    // all of them must go. (Before the simulation starts none has been handed out, and
    // the sockets are not resolved yet.)
    if (sc_get_status() == SC_ELABORATION)
        return;
    for (unsigned i = 0; i < targ_socket.size(); ++i)
        targ_socket[i]->invalidate_direct_mem_ptr(0, ~sc_dt::uint64(0));
}

sc_time Bus::burst_time(const tlm_generic_payload& trans) const {
    const unsigned overhead = trans.is_write() ? lat_wr_ : lat_rd_;
    return (overhead + bus_beats(trans.get_address(), trans.get_data_length())) * kClk;
}

const Bus::Range* Bus::decode(std::uint64_t addr, std::uint64_t len) const {
    for (const Range& r : map_)
        if (addr >= r.base && addr - r.base < r.size && len <= r.size - (addr - r.base))
            return &r;
    return nullptr;
}

// ---------------------------------------------------------------- LT, DMI, debug

void Bus::b_transport(int, tlm_generic_payload& trans, sc_time& delay) {
    delay += burst_time(trans);
    if (const Range* r = decode(trans.get_address(), trans.get_data_length()))
        init_socket[r->port]->b_transport(trans, delay);
    else
        trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
}

bool Bus::get_direct_mem_ptr(int, tlm_generic_payload& trans, tlm::tlm_dmi& dmi) {
    const Range* r = decode(trans.get_address(), 1);
    if (!r || !init_socket[r->port]->get_direct_mem_ptr(trans, dmi))
        return false;
    // Never hand out more than the mapping covers.
    if (dmi.get_start_address() < r->base)
        dmi.set_start_address(r->base);
    if (dmi.get_end_address() > r->base + r->size - 1)
        dmi.set_end_address(r->base + r->size - 1);
    // tlm_dmi latencies are per access. A one-beat access costs LAT + 1 cycles; a master
    // doing a b-beat burst through the pointer adds (b - 1) cycles of data (one beat per
    // cycle, REGISTERS.md 1), giving the LAT + b of 5.1.
    dmi.set_read_latency(dmi.get_read_latency() + (lat_rd_ + 1) * kClk);
    dmi.set_write_latency(dmi.get_write_latency() + (lat_wr_ + 1) * kClk);
    return true;
}

unsigned Bus::transport_dbg(int, tlm_generic_payload& trans) {
    const Range* r = decode(trans.get_address(), trans.get_data_length());
    return r ? init_socket[r->port]->transport_dbg(trans) : 0;
}

void Bus::invalidate_direct_mem_ptr(int, sc_dt::uint64 start, sc_dt::uint64 end) {
    for (unsigned i = 0; i < targ_socket.size(); ++i)
        targ_socket[i]->invalidate_direct_mem_ptr(start, end);
}

// ---------------------------------------------------------------- AT

tlm_sync_enum Bus::nb_transport_fw(int port, tlm_generic_payload& trans, tlm_phase& phase,
                                   sc_time& delay) {
    if (phase == tlm::BEGIN_REQ) {
        if (trans.has_mm())
            trans.acquire();
        txns_[&trans] = {static_cast<unsigned>(port), Stage::in_peq};
        peq_.notify(trans, phase, delay);  // honours the annotated start time
        return tlm::TLM_ACCEPTED;
    }
    if (phase == tlm::END_RESP) {
        forget(trans);
        return tlm::TLM_COMPLETED;
    }
    if (phase == CANCEL_REQ) {
        cancel(trans);
        return tlm::TLM_COMPLETED;
    }
    SC_REPORT_FATAL(name(), "unexpected phase on nb_transport_fw");
    return tlm::TLM_COMPLETED;
}

void Bus::peq_cb(tlm_generic_payload& trans, const tlm_phase& phase) {
    if (phase != tlm::BEGIN_REQ)  // the only phase that goes through the PEQ
        SC_REPORT_FATAL(name(), "unexpected phase in the request queue");
    auto it = txns_.find(&trans);
    if (it->second.stage == Stage::cancelled_in_peq) {  // withdrawn before its start time
        forget(trans);
        return;
    }
    it->second.stage = Stage::queued;
    waiting_[it->second.port].push_back(&trans);
    try_grant();
}

void Bus::try_grant() {
    if (active_)
        return;
    const unsigned ports = static_cast<unsigned>(waiting_.size());
    for (unsigned i = 0; i < ports; ++i) {
        const unsigned port = (rr_next_ + i) % ports;
        if (waiting_[port].empty())
            continue;
        active_ = waiting_[port].front();
        waiting_[port].pop_front();
        txns_.at(active_).stage = Stage::active;
        active_since_ = sc_time_stamp();
        rr_next_ = (port + 1) % ports;
        burst_end_ev_.notify(burst_time(*active_));
        tlm_phase end_req = tlm::END_REQ;
        sc_time zero = SC_ZERO_TIME;
        targ_socket[port]->nb_transport_bw(*active_, end_req, zero);
        return;
    }
}

void Bus::burst_end() {
    tlm_generic_payload& trans = *active_;
    active_ = nullptr;
    Txn& txn = txns_.at(&trans);
    if (txn.stage == Stage::leftover) {  // withdrawn while on the bus: no data, no response
        forget(trans);
        try_grant();
        return;
    }
    txn.stage = Stage::responding;
    const unsigned port = txn.port;

    // The data moves at the last beat, so a burst withdrawn before then (leftover, above)
    // never reaches the target.
    if (const Range* r = decode(trans.get_address(), trans.get_data_length())) {
        tlm_phase begin_req = tlm::BEGIN_REQ;
        sc_time zero = SC_ZERO_TIME;
        if (init_socket[r->port]->nb_transport_fw(trans, begin_req, zero) != tlm::TLM_COMPLETED)
            SC_REPORT_FATAL(name(), "targets on this bus must complete AT requests at once");
    } else {
        trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
    }

    // The bus is free from this instant (5.2: a burst holds it to its last beat).
    try_grant();

    tlm_phase phase = tlm::BEGIN_RESP;
    sc_time zero = SC_ZERO_TIME;
    const tlm_sync_enum s = targ_socket[port]->nb_transport_bw(trans, phase, zero);
    if (s == tlm::TLM_COMPLETED || (s == tlm::TLM_UPDATED && phase == tlm::END_RESP))
        forget(trans);
    // Otherwise END_RESP arrives later on the forward path.
}

void Bus::cancel(tlm_generic_payload& trans) {
    auto it = txns_.find(&trans);
    if (it == txns_.end())
        return;
    switch (it->second.stage) {
    case Stage::in_peq:
        // Keep our reference until the PEQ hands the payload back, so the pool cannot
        // reuse it while that entry is still pending.
        it->second.stage = Stage::cancelled_in_peq;
        return;
    case Stage::cancelled_in_peq:
        return;
    case Stage::queued: {
        auto& q = waiting_[it->second.port];
        for (auto qi = q.begin(); qi != q.end(); ++qi)
            if (*qi == &trans) {
                q.erase(qi);
                break;
            }
        break;
    }
    case Stage::active:
        if (active_since_ == sc_time_stamp()) {
            // Granted at this instant: no beat of it is on the bus yet, so nothing is left
            // over (an ABORT at instant T comes after the hardware's own events at T, 4.4,
            // but before the next burst's first cycle).
            burst_end_ev_.cancel();
            active_ = nullptr;
            break;
        }
        // Keeps the bus to its last beat; burst_end() then drops it without a response.
        it->second.stage = Stage::leftover;
        return;
    case Stage::leftover:
        return;
    case Stage::responding:  // already answered; CANCEL_REQ stands in for END_RESP
        break;
    }
    forget(trans);
    try_grant();
}

void Bus::forget(tlm_generic_payload& trans) {
    if (txns_.erase(&trans) && trans.has_mm())
        trans.release();
}

tlm_sync_enum Bus::nb_transport_bw(int, tlm_generic_payload&, tlm_phase&, sc_time&) {
    // Targets on this bus complete every request inside nb_transport_fw.
    SC_REPORT_FATAL(name(), "unexpected nb_transport_bw from a target");
    return tlm::TLM_COMPLETED;
}

}  // namespace chipsim
