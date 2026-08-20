// SPDX-License-Identifier: MIT
//
// AxiMem: AXI4 slave memory model of the vector platform (docs/REGISTERS.md section 8).
//
// * RAM at 0x4000_0000, 128 MiB, backed by a lazily-committed anonymous mapping. Every other
//   address, and any burst with AxUSER[0] set (address bits above 40), answers DECERR.
// * Timing, as seen by the master (spec 5.1):
//     read  burst of b beats: AR handshake in the first cycle, first beat LAT_RD edges after
//           it, one beat per cycle  -> LAT_RD + b cycles from ARVALID to the last beat;
//     write burst of b beats: AW and W beats accepted without stall, BRESP LAT_WR edges after
//           WLAST                    -> LAT_WR + b cycles from AWVALID to BRESP.
//   LAT_RD and LAT_WR must be >= 1: AXI needs one edge between an address and its response.
// * Atomicity (spec 4.1): a write burst is committed only if every beat is in range, else
//   nothing is written and BRESP is DECERR. A read burst returns DECERR on every bad beat.
// * One read and one write burst at a time (the DMA master never has more outstanding).
//
// The model is a Moore machine: outputs() depends only on state, clock() applies one rising
// edge given the master's signals sampled just before it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

class AxiMem {
 public:
  static constexpr uint64_t kRamBase = 0x40000000ull;
  static constexpr uint64_t kRamSize = 0x08000000ull;

  // Signals driven by the master, sampled before the edge.
  struct In {
    bool     arvalid = false;
    uint64_t araddr  = 0;
    unsigned arlen   = 0;
    bool     aruser  = false;
    bool     rready  = false;
    bool     awvalid = false;
    uint64_t awaddr  = 0;
    unsigned awlen   = 0;
    bool     awuser  = false;
    bool     wvalid  = false;
    uint64_t wdata   = 0;
    uint8_t  wstrb   = 0;
    bool     wlast   = false;
    bool     bready  = false;
  };
  // Signals driven by this slave.
  struct Out {
    bool     arready = false;
    bool     rvalid  = false;
    uint64_t rdata   = 0;
    unsigned rresp   = 0;
    bool     rlast   = false;
    bool     awready = false;
    bool     wready  = false;
    bool     bvalid  = false;
    unsigned bresp   = 0;
  };

  AxiMem(unsigned lat_rd, unsigned lat_wr);
  ~AxiMem();
  AxiMem(const AxiMem&) = delete;
  AxiMem& operator=(const AxiMem&) = delete;

  static bool in_ram(uint64_t addr, uint64_t len) {
    return addr >= kRamBase && len <= kRamSize && addr - kRamBase <= kRamSize - len;
  }

  // Zero-time backdoor access (vector MW / MF / MR). Throws std::out_of_range outside RAM.
  void poke(uint64_t addr, const uint8_t* src, size_t len);
  void peek(uint64_t addr, uint8_t* dst, size_t len) const;
  uint8_t  peek8(uint64_t addr) const;
  uint64_t peek64(uint64_t addr) const;

  Out  outputs() const;
  void clock(const In& in);   // one rising edge
  void reset();               // drop any burst in progress

  unsigned lat_rd() const { return lat_rd_; }
  unsigned lat_wr() const { return lat_wr_; }

 private:
  bool beat_ok(uint64_t addr, bool user) const { return !user && in_ram(addr, 8); }

  unsigned lat_rd_, lat_wr_;
  uint8_t* ram_ = nullptr;

  // Read burst in progress
  bool     rd_active_ = false;
  uint64_t rd_addr_   = 0;
  unsigned rd_beats_  = 0;
  unsigned rd_idx_    = 0;
  unsigned rd_delay_  = 0;    // response countdown; a beat is offered when it is 1
  bool     rd_user_   = false;

  // Write burst in progress
  bool     aw_have_   = false;
  uint64_t aw_addr_   = 0;
  unsigned aw_beats_  = 0;
  bool     aw_user_   = false;
  bool     w_last_    = false;
  std::vector<std::pair<uint64_t, uint8_t>> w_beats_;
  bool     b_pending_ = false;
  unsigned b_delay_   = 0;
  unsigned b_resp_    = 0;
};
