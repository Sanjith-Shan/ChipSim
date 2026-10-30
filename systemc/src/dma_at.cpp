// SPDX-License-Identifier: MIT
#include "dma_at.h"

#include "bus.h"

namespace chipsim {

using namespace sc_core;
using tlm::tlm_generic_payload;
using tlm::tlm_phase;
using tlm::tlm_sync_enum;

DmaAt::DmaAt(sc_module_name name) : DmaEngine(name), master("master"), peq_(this, &DmaAt::peq_cb) {
    master.register_nb_transport_bw(this, &DmaAt::nb_transport_bw);

    SC_METHOD(arbitrate);
    sensitive << arbitrate_ev_;
    dont_initialize();
}

DmaEngine::BusResult DmaAt::bus_read(unsigned ch, std::uint64_t addr, unsigned char* buf,
                                     unsigned len) {
    return burst(ch, tlm::TLM_READ_COMMAND, addr, buf, len);
}

DmaEngine::BusResult DmaAt::bus_write(unsigned ch, std::uint64_t addr, unsigned char* buf,
                                      unsigned len) {
    return burst(ch, tlm::TLM_WRITE_COMMAND, addr, buf, len);
}

bool DmaAt::elapse(unsigned ch, unsigned cycles) {
    return sleep_until(ch, sc_time_stamp() + cycles * kClk);
}

bool DmaAt::sync(unsigned ch) {
    return !stale(ch);  // an AT thread is never ahead of simulated time
}

void DmaAt::reset_style() {
    // 6: the round-robin pointer returns to channel 0. A burst still on the port is
    // cancelled by its own thread, which sees the reset at this same instant.
    rr_next_ = 0;
}

// ---------------------------------------------------------------- port arbitration

bool DmaAt::acquire_port(unsigned ch) {
    wants_port_[ch] = true;
    preempt_same_instant_grant(ch);
    arbitrate_ev_.notify(SC_ZERO_TIME);
    while (port_owner_ != static_cast<int>(ch)) {
        if (stale(ch)) {
            wants_port_[ch] = false;
            return false;
        }
        wait(wake(ch));
    }
    if (stale(ch)) {  // granted, but abandoned before the thread ran
        release_port(ch);
        return false;
    }
    return true;
}

// 5.2: all requests raised in the same cycle compete together, including the first fetch
// of a START written in that cycle. Arbitration waits for the instant to settle, but a
// register write at instant T is applied after the hardware's own activity at T (4.4), so
// a grant made at T can predate a request that a START at T raises. Such a grant has not
// used a single bus cycle; if the late request has priority under the pointer the grant
// was made with, the grant is taken back and arbitration runs again with both requests.
void DmaAt::preempt_same_instant_grant(unsigned ch) {
    if (port_owner_ < 0 || port_granted_at_ != sc_time_stamp())
        return;
    const auto rank = [this](unsigned c) {
        return (c + CSDMA_NUM_CH - rr_at_grant_) % CSDMA_NUM_CH;
    };
    const unsigned owner = static_cast<unsigned>(port_owner_);
    if (rank(ch) >= rank(owner))
        return;
    preempted_[owner] = true;  // its thread withdraws the burst and asks again
    wants_port_[owner] = true;
    port_owner_ = -1;
    rr_next_ = rr_at_grant_;
    wake(owner).notify();
}

void DmaAt::release_port(unsigned ch) {
    if (port_owner_ != static_cast<int>(ch))
        return;  // taken back meanwhile (preempt_same_instant_grant)
    port_owner_ = -1;
    arbitrate_ev_.notify(SC_ZERO_TIME);
}

void DmaAt::arbitrate() {
    if (port_owner_ >= 0)
        return;
    // Let every process with something left to do at this instant run first: a channel
    // whose decode ends now, or whose previous burst just ended, asks for the port in a
    // later delta cycle than one that has been waiting.
    if (sc_pending_activity_at_current_time()) {
        arbitrate_ev_.notify(SC_ZERO_TIME);
        return;
    }
    for (unsigned i = 0; i < CSDMA_NUM_CH; ++i) {
        const unsigned ch = (rr_next_ + i) % CSDMA_NUM_CH;
        if (!wants_port_[ch])
            continue;
        wants_port_[ch] = false;
        port_owner_ = static_cast<int>(ch);
        port_granted_at_ = sc_time_stamp();
        rr_at_grant_ = rr_next_;
        preempted_[ch] = false;
        rr_next_ = (ch + 1) % CSDMA_NUM_CH;
        wake(ch).notify();
        return;
    }
}

// ---------------------------------------------------------------- one burst

DmaEngine::BusResult DmaAt::burst(unsigned ch, tlm::tlm_command cmd, std::uint64_t addr,
                                  unsigned char* buf, unsigned len) {
    for (;;) {
        if (!acquire_port(ch))
            return BusResult::stale;

        tlm_generic_payload& trans = *pool_.allocate();
        trans.acquire();
        trans.set_command(cmd);
        trans.set_address(addr);
        trans.set_data_ptr(buf);
        trans.set_data_length(len);
        trans.set_streaming_width(len);
        trans.set_byte_enable_ptr(nullptr);
        trans.set_dmi_allowed(false);
        trans.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
        in_flight_ = &trans;
        responded_ = false;
        granted_ = sc_time_stamp();

        tlm_phase phase = tlm::BEGIN_REQ;
        sc_time delay = SC_ZERO_TIME;
        const tlm_sync_enum status = master->nb_transport_fw(trans, phase, delay);
        if (status != tlm::TLM_ACCEPTED)
            granted_ += delay;  // accepted in the call (END_REQ, BEGIN_RESP or COMPLETED)
        if (status == tlm::TLM_COMPLETED) {
            // Target finished in the call: the transaction is over after `delay`.
            responded_ = true;
            sleep_until(ch, sc_time_stamp() + delay);
        } else if (status == tlm::TLM_UPDATED && phase == tlm::BEGIN_RESP) {
            trans.acquire();  // released by peq_cb, as for the backward path
            peq_.notify(trans, phase, delay);  // early response; END_REQ implied
        }
        // TLM_ACCEPTED, or TLM_UPDATED with END_REQ: the response comes on the backward path.

        while (!responded_ && !stale(ch) && !preempted_[ch])
            wait(wake(ch));

        const bool cancelled = !responded_;
        if (cancelled) {
            // ABORT or SOFT_RESET while the burst is in flight, or the grant was taken back
            // at its own instant: withdraw it. Its data never reaches the target; if it
            // already holds the bus it keeps it until its last beat (5.2 "Leftover
            // bursts"), so the next request on the port queues behind it. A burst granted
            // at this instant has not used the bus and is simply dropped.
            phase = CANCEL_REQ;
            delay = SC_ZERO_TIME;
            master->nb_transport_fw(trans, phase, delay);
        }
        if (in_flight_ == &trans)
            in_flight_ = nullptr;
        const bool ok = trans.is_response_ok();
        trans.release();
        if (cancelled && preempted_[ch] && !stale(ch)) {
            preempted_[ch] = false;  // the port already went to the winner: ask again
            continue;
        }
        release_port(ch);
        if (observer_)
            observer_({ch, cmd == tlm::TLM_WRITE_COMMAND, addr, len, granted_, sc_time_stamp(),
                       cancelled});
        if (stale(ch))
            return BusResult::stale;
        return ok ? BusResult::ok : BusResult::error;
    }
}

tlm_sync_enum DmaAt::nb_transport_bw(tlm_generic_payload& trans, tlm_phase& phase,
                                     sc_time& delay) {
    // Hold a reference while the phase waits in the queue: if the burst is cancelled
    // meanwhile, the pool must not hand this payload to the next burst yet.
    trans.acquire();
    peq_.notify(trans, phase, delay);
    return tlm::TLM_ACCEPTED;
}

void DmaAt::peq_cb(tlm_generic_payload& trans, const tlm_phase& phase) {
    // Phases for anything but the burst in flight belong to one that was cancelled.
    if (&trans == in_flight_ && phase == tlm::END_REQ)
        granted_ = sc_time_stamp();
    if (&trans == in_flight_ && phase == tlm::BEGIN_RESP) {
        tlm_phase end_resp = tlm::END_RESP;
        sc_time zero = SC_ZERO_TIME;
        master->nb_transport_fw(trans, end_resp, zero);
        responded_ = true;
        wake(static_cast<unsigned>(port_owner_)).notify();
    }
    trans.release();
}

}  // namespace chipsim
