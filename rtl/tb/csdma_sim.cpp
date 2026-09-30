// SPDX-License-Identifier: MIT
#include "csdma_sim.h"

#include <stdexcept>

#include "Vcsdma_top.h"
#include "Vcsdma_top___024root.h"
#include "verilated.h"
#include "verilated_fst_c.h"

namespace {
constexpr uint64_t kMaxRegCycles = 1000;   // a register access that takes longer is a hang
constexpr uint32_t kSoftResetOff = 0x00C;
}  // namespace

CsdmaSim::CsdmaSim(const Config& cfg) : cfg_(cfg) {
  ctx_ = std::make_unique<VerilatedContext>();
  ctx_->timeunit(-9);
  ctx_->timeprecision(-9);
  if (!cfg_.trace_path.empty()) ctx_->traceEverOn(true);
  top_ = std::make_unique<Vcsdma_top>(ctx_.get(), "csdma_top");
  mem_ = std::make_unique<AxiMem>(cfg_.lat_rd, cfg_.lat_wr);
  if (!cfg_.trace_path.empty()) {
    trace_ = std::make_unique<VerilatedFstC>();
    top_->trace(trace_.get(), 99);
    trace_->open(cfg_.trace_path.c_str());
  }

  // Synchronous reset: hold rst_n low for a few edges; time 0 is the first edge after it.
  top_->rst_n = 0;
  drive_inputs();
  for (int i = 0; i < 4; ++i) {
    top_->clk = 0;
    top_->eval();
    top_->clk = 1;
    top_->eval();
  }
  top_->rst_n = 1;
  top_->clk   = 0;
  top_->eval();
  if (trace_) trace_->dump(0);
}

CsdmaSim::~CsdmaSim() {
  top_->final();
  if (trace_) trace_->close();
}

void CsdmaSim::drive_inputs() {
  const AxiMem::Out o = mem_->outputs();
  top_->m_axi_arready = o.arready;
  top_->m_axi_rvalid  = o.rvalid;
  top_->m_axi_rdata   = o.rdata;
  top_->m_axi_rresp   = o.rresp;
  top_->m_axi_rlast   = o.rlast;
  top_->m_axi_awready = o.awready;
  top_->m_axi_wready  = o.wready;
  top_->m_axi_bvalid  = o.bvalid;
  top_->m_axi_bresp   = o.bresp;

  top_->s_axil_awvalid = awvalid_;
  top_->s_axil_awaddr  = awaddr_;
  top_->s_axil_wvalid  = wvalid_;
  top_->s_axil_wdata   = wdata_;
  top_->s_axil_wstrb   = wstrb_;
  top_->s_axil_bready  = 1;
  top_->s_axil_arvalid = arvalid_;
  top_->s_axil_araddr  = araddr_;
  top_->s_axil_rready  = 1;
}

// One clock cycle: settle the low phase with this cycle's inputs, sample every handshake,
// then apply the rising edge to the DUT and to the testbench models together.
void CsdmaSim::sample_and_clock() {
  drive_inputs();
  top_->clk = 0;
  top_->eval();
  if (trace_) trace_->dump(cycle_ * 10 + 5);

  const AxiMem::Out mo = mem_->outputs();
  AxiMem::In in;
  in.arvalid = top_->m_axi_arvalid;
  in.araddr  = top_->m_axi_araddr;
  in.arlen   = top_->m_axi_arlen;
  in.aruser  = top_->m_axi_aruser & 1;
  in.rready  = top_->m_axi_rready;
  in.awvalid = top_->m_axi_awvalid;
  in.awaddr  = top_->m_axi_awaddr;
  in.awlen   = top_->m_axi_awlen;
  in.awuser  = top_->m_axi_awuser & 1;
  in.wvalid  = top_->m_axi_wvalid;
  in.wdata   = top_->m_axi_wdata;
  in.wstrb   = top_->m_axi_wstrb;
  in.wlast   = top_->m_axi_wlast;
  in.bready  = top_->m_axi_bready;

  // Arbiter observation (public signals) for the round-robin reference check.
  auto* root = top_->rootp;
  int granted = -1;
  if (root->csdma_top__DOT__arb_accept && root->csdma_top__DOT__arb_gnt_valid) {
    granted = root->csdma_top__DOT__arb_gnt_idx;
    const unsigned req = root->csdma_top__DOT__arb_req;
    int expect = -1;
    for (int i = 0; i < 4 && expect < 0; ++i)
      if (req & (1u << ((rr_ptr_ + i) % 4))) expect = (rr_ptr_ + i) % 4;
    ++rr_checks;
    if (expect != granted) ++rr_errors;
    rr_ptr_ = (granted + 1) % 4;
    grants.push_back(granted);
  }

  const uint64_t edge = cycle_ + 1;
  if (record_bus) {
    if (in.arvalid && mo.arready)
      bursts.push_back({edge, false, in.araddr, in.arlen + 1, in.aruser, granted});
    if (in.awvalid && mo.awready)
      bursts.push_back({edge, true, in.awaddr, in.awlen + 1, in.awuser, granted});
    if (in.wvalid && mo.wready) wbeats.push_back({edge, in.wstrb, in.wlast});
  }

  const bool aw_hs = awvalid_ && top_->s_axil_awready && wvalid_ && top_->s_axil_wready;
  const bool ar_hs = arvalid_ && top_->s_axil_arready;
  const bool r_hs  = top_->s_axil_rvalid;   // rready is always 1
  const bool b_hs  = top_->s_axil_bvalid;   // bready is always 1
  const uint32_t rdata = top_->s_axil_rdata;
  const unsigned rresp = top_->s_axil_rresp;
  const unsigned bresp = top_->s_axil_bresp;

  // Rising edge
  top_->clk = 1;
  top_->eval();
  mem_->clock(in);
  cycle_ = edge;
  if (trace_) trace_->dump(cycle_ * 10);

  if (aw_hs) {
    awvalid_ = wvalid_ = false;
    aw_done_ = true;
    if (soft_reset_pending_) rr_ptr_ = 0;   // the soft reset acts on this edge
    soft_reset_pending_ = false;
  }
  if (ar_hs) {
    arvalid_ = false;
    ar_done_ = true;
  }
  if (r_hs) {
    r_done_ = true;
    rdata_  = rdata;
    rresp_  = rresp;
  }
  if (b_hs) last_bresp_ = bresp;

  const uint8_t now = top_->irq;
  if (now != irq_) {
    for (int ch = 0; ch < 4; ++ch) {
      const uint8_t bit = uint8_t(1u << ch);
      if ((now ^ irq_) & bit && on_irq) on_irq(ch, (now & bit) ? 1 : 0, cycle_);
    }
    irq_ = now;
  }
  if (ctx_->gotFinish()) throw std::runtime_error("simulation stopped ($stop/$finish)");
}

uint32_t CsdmaSim::peek_reg(uint32_t off) {
  top_->dbg_raddr = off & 0xFFF;
  top_->eval();   // combinational only: the clock does not change
  return top_->dbg_rdata;
}

uint8_t CsdmaSim::busy_mask() const { return top_->rootp->csdma_top__DOT__ch_busy; }
bool    CsdmaSim::bus_busy() const { return top_->rootp->csdma_top__DOT__axi_busy; }

void CsdmaSim::tick(uint64_t n) {
  for (uint64_t i = 0; i < n; ++i) sample_and_clock();
}

uint64_t CsdmaSim::write(uint32_t off, uint32_t val, uint8_t strb) {
  awvalid_ = wvalid_ = true;
  awaddr_  = off;
  wdata_   = val;
  wstrb_   = strb;
  aw_done_ = false;
  soft_reset_pending_ = (off == kSoftResetOff) && (val & 1) && strb == 0xF;
  for (uint64_t i = 0; !aw_done_; ++i) {
    if (i == kMaxRegCycles) throw std::runtime_error("register write hung");
    sample_and_clock();
  }
  return cycle_;
}

uint32_t CsdmaSim::read(uint32_t off, uint64_t* sample_cycle, bool* slverr) {
  arvalid_ = true;
  araddr_  = off;
  ar_done_ = r_done_ = false;
  for (uint64_t i = 0; !ar_done_; ++i) {
    if (i == kMaxRegCycles) throw std::runtime_error("register read hung (AR)");
    sample_and_clock();
  }
  const uint64_t sampled = cycle_ - 1;   // RDATA was registered from the state before this edge
  for (uint64_t i = 0; !r_done_; ++i) {
    if (i == kMaxRegCycles) throw std::runtime_error("register read hung (R)");
    sample_and_clock();
  }
  if (sample_cycle) *sample_cycle = sampled;
  if (slverr) *slverr = (rresp_ != 0);
  return rdata_;
}
