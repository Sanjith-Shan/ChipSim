// SPDX-License-Identifier: MIT
// Memory manager for generic payloads used on the AT (nb_transport) path.
#pragma once

#include <memory>
#include <vector>

#include <tlm>

namespace chipsim {

// Reference-counted payloads (TLM-2.0 memory management). An AT transaction outlives the
// nb_transport call that started it, and the bus may hold on to a cancelled one for a
// while; with acquire/release a payload goes back to the pool only once nobody refers to
// it, so it is never reused while an old phase for it is still queued somewhere.
class PayloadPool : public tlm::tlm_mm_interface {
public:
    tlm::tlm_generic_payload* allocate() {
        if (free_.empty()) {
            all_.push_back(std::make_unique<tlm::tlm_generic_payload>(this));
            return all_.back().get();
        }
        tlm::tlm_generic_payload* trans = free_.back();
        free_.pop_back();
        return trans;
    }

    // Called by tlm_generic_payload::release() when the reference count drops to zero.
    void free(tlm::tlm_generic_payload* trans) override {
        trans->reset();  // drops extensions; the owner sets every attribute on reuse
        free_.push_back(trans);
    }

private:
    std::vector<std::unique_ptr<tlm::tlm_generic_payload>> all_;
    std::vector<tlm::tlm_generic_payload*> free_;
};

}  // namespace chipsim
