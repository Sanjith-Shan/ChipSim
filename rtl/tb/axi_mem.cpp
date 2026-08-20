// SPDX-License-Identifier: MIT
#include "axi_mem.h"

#include <sys/mman.h>

#include <cstring>
#include <stdexcept>
#include <string>

namespace {
constexpr unsigned kRespOkay   = 0;
constexpr unsigned kRespDecerr = 3;
}  // namespace

AxiMem::AxiMem(unsigned lat_rd, unsigned lat_wr) : lat_rd_(lat_rd), lat_wr_(lat_wr) {
  if (lat_rd < 1 || lat_wr < 1)
    throw std::invalid_argument("lat_rd and lat_wr must be >= 1 for the RTL memory model");
  void* p = mmap(nullptr, kRamSize, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) throw std::runtime_error("AxiMem: mmap of 128 MiB failed");
  ram_ = static_cast<uint8_t*>(p);
}

AxiMem::~AxiMem() { munmap(ram_, kRamSize); }

void AxiMem::poke(uint64_t addr, const uint8_t* src, size_t len) {
  if (!in_ram(addr, len)) throw std::out_of_range("memory write outside RAM: " + std::to_string(addr));
  std::memcpy(ram_ + (addr - kRamBase), src, len);
}

void AxiMem::peek(uint64_t addr, uint8_t* dst, size_t len) const {
  if (!in_ram(addr, len)) throw std::out_of_range("memory read outside RAM: " + std::to_string(addr));
  std::memcpy(dst, ram_ + (addr - kRamBase), len);
}

uint8_t AxiMem::peek8(uint64_t addr) const {
  uint8_t v;
  peek(addr, &v, 1);
  return v;
}

uint64_t AxiMem::peek64(uint64_t addr) const {
  uint64_t v;   // host is little-endian (x86-64), like the bus
  peek(addr, reinterpret_cast<uint8_t*>(&v), 8);
  return v;
}

AxiMem::Out AxiMem::outputs() const {
  Out o;
  o.arready = !rd_active_;
  if (rd_active_ && rd_delay_ == 1) {
    const uint64_t a = rd_addr_ + 8ull * rd_idx_;
    o.rvalid = true;
    o.rlast  = (rd_idx_ + 1 == rd_beats_);
    if (beat_ok(a, rd_user_)) {
      o.rdata = peek64(a);
      o.rresp = kRespOkay;
    } else {
      o.rresp = kRespDecerr;
    }
  }
  o.awready = !aw_have_ && !b_pending_;
  o.wready  = !w_last_ && !b_pending_;
  o.bvalid  = b_pending_ && b_delay_ == 1;
  o.bresp   = b_resp_;
  return o;
}

void AxiMem::clock(const In& in) {
  const Out o = outputs();

  // ---- read channel ----
  if (rd_active_) {
    if (o.rvalid && in.rready) {
      if (++rd_idx_ == rd_beats_) rd_active_ = false;
    } else if (rd_delay_ > 1) {
      --rd_delay_;
    }
  } else if (in.arvalid) {   // arready is high whenever no read is active
    rd_active_ = true;
    rd_addr_   = in.araddr;
    rd_beats_  = in.arlen + 1;
    rd_idx_    = 0;
    rd_delay_  = lat_rd_;
    rd_user_   = in.aruser;
  }

  // ---- write channel ----
  if (b_pending_) {
    if (o.bvalid && in.bready) {
      b_pending_ = false;
      aw_have_   = false;
      w_last_    = false;
      w_beats_.clear();
    } else if (b_delay_ > 1) {
      --b_delay_;
    }
    return;
  }
  if (in.awvalid && o.awready) {
    aw_have_  = true;
    aw_addr_  = in.awaddr;
    aw_beats_ = in.awlen + 1;
    aw_user_  = in.awuser;
  }
  if (in.wvalid && o.wready) {
    w_beats_.emplace_back(in.wdata, in.wstrb);
    if (in.wlast) w_last_ = true;
  }
  if (aw_have_ && w_last_) {
    if (w_beats_.size() != aw_beats_)
      throw std::runtime_error("AXI protocol: WLAST beat count differs from AWLEN+1");
    bool ok = true;
    for (unsigned i = 0; i < aw_beats_; ++i) ok = ok && beat_ok(aw_addr_ + 8ull * i, aw_user_);
    if (ok) {   // commit the whole burst at once
      for (unsigned i = 0; i < aw_beats_; ++i) {
        uint8_t* p = ram_ + (aw_addr_ + 8ull * i - kRamBase);
        for (unsigned b = 0; b < 8; ++b)
          if (w_beats_[i].second & (1u << b)) p[b] = uint8_t(w_beats_[i].first >> (8 * b));
      }
    }
    b_pending_ = true;
    b_delay_   = lat_wr_;
    b_resp_    = ok ? kRespOkay : kRespDecerr;
  }
}

void AxiMem::reset() {
  rd_active_ = false;
  aw_have_   = false;
  w_last_    = false;
  b_pending_ = false;
  w_beats_.clear();
}
