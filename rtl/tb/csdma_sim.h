// SPDX-License-Identifier: MIT
//
// CsdmaSim: the Verilated csdma_top with its environment.
//
//   AXI4-Lite BFM --> csdma_top --> AxiMem (vector-platform RAM)
//                        |
//                        +--> irq[3:0] edge recorder
//
// Time: cycle() counts rising clock edges since the end of reset; 1 cycle = 10 ns. State
// that a rising edge produces is "at" that edge's time. A register write is *accepted* on
// the edge that samples its AW/W handshake and takes effect there.
//
// Register access costs (the bus interface is not zero-time):
//   write: 1 cycle  (AW+W handshake on the first edge; BRESP is collected in the background)
//   read:  2 cycles (AR handshake, then RDATA). The value is the register state at the
//          start of the read, i.e. after edge cycle()-at-entry.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "axi_mem.h"

class Vcsdma_top;
class VerilatedContext;
class VerilatedFstC;

class CsdmaSim {
 public:
  struct Config {
    unsigned    lat_rd = 2;
    unsigned    lat_wr = 2;
    std::string trace_path;   // FST waveform if non-empty
  };

  // One burst address handshake seen on the AXI master port.
  struct Burst {
    uint64_t cycle;    // edge of the AR/AW handshake
    bool     write;
    uint64_t addr;
    unsigned beats;
    bool     user;     // AxUSER[0]: address bits above 40 were set
    int      ch;       // channel the arbiter granted, -1 if not known
  };
  // One W beat.
  struct WBeat {
    uint64_t cycle;
    uint8_t  strb;
    bool     last;
  };

  explicit CsdmaSim(const Config& cfg);
  ~CsdmaSim();
  CsdmaSim(const CsdmaSim&) = delete;
  CsdmaSim& operator=(const CsdmaSim&) = delete;

  uint64_t cycle() const { return cycle_; }
  uint64_t time_ns() const { return cycle_ * 10; }
  void     tick(uint64_t n = 1);

  // Register access through the AXI4-Lite BFM. write() returns the accept edge.
  uint64_t write(uint32_t off, uint32_t val, uint8_t strb = 0xF);
  uint32_t read(uint32_t off, uint64_t* sample_cycle = nullptr, bool* slverr = nullptr);
  unsigned last_bresp() const { return last_bresp_; }   // of the most recent completed write

  uint8_t irq() const { return irq_; }
  uint8_t busy_mask() const;   // CH_STATUS.BUSY of every channel (observation only)
  bool    bus_busy() const;    // the AXI master has a burst in flight (incl. a leftover one)
  // Idle in the CONTRACT sense: no channel BUSY and no burst in flight.
  bool    engine_idle() const { return busy_mask() == 0 && !bus_busy(); }
  // Zero-time backdoor read through the RTL's debug read port: the value a bus read issued
  // now would return, without spending a cycle. Registers have no read side effects.
  uint32_t peek_reg(uint32_t off);
  AxiMem& mem() { return *mem_; }

  // Observers
  std::function<void(int ch, int level, uint64_t cycle)> on_irq;   // every irq-line edge
  std::vector<Burst> bursts;                                       // all address handshakes
  std::vector<WBeat> wbeats;                                       // all W beats
  bool record_bus = false;
  // Round-robin reference check: every arbiter accept is compared with a reference model.
  uint64_t rr_checks = 0;
  uint64_t rr_errors = 0;
  std::vector<int> grants;                                          // granted channel per accept

 private:
  void drive_inputs();
  void sample_and_clock();

  Config                            cfg_;
  std::unique_ptr<VerilatedContext> ctx_;
  std::unique_ptr<Vcsdma_top>       top_;
  std::unique_ptr<VerilatedFstC>    trace_;
  std::unique_ptr<AxiMem>           mem_;
  uint64_t cycle_ = 0;
  uint8_t  irq_   = 0;
  int      rr_ptr_ = 0;

  // AXI4-Lite BFM state (Moore outputs)
  bool     awvalid_ = false, wvalid_ = false, arvalid_ = false;
  uint32_t awaddr_ = 0, wdata_ = 0, araddr_ = 0;
  uint8_t  wstrb_ = 0xF;
  bool     aw_done_ = false, ar_done_ = false, r_done_ = false;
  uint32_t rdata_ = 0;
  unsigned rresp_ = 0, last_bresp_ = 0;
  bool     soft_reset_pending_ = false;
};
