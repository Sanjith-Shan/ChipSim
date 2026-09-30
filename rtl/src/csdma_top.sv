// SPDX-License-Identifier: MIT
//
// csdma_top: ChipSim 4-channel descriptor DMA engine (docs/REGISTERS.md, spec v1.0).
//
//            AXI4-Lite slave (32-bit)                          irq[3:0]
//                    |                                            ^
//            +-------v--------------------------------------------+-------+
//            |                  csdma_regs                                |
//            |  register file, IRQ_STATUS/MASK, PERF counters, strobes    |
//            +---+-------------+-------------+-------------+--------------+
//                | cfg/strobes | status/events (x4)        |
//            +---v---+     +---v---+     +---v---+     +---v---+
//            | ch 0  |     | ch 1  |     | ch 2  |     | ch 3  |   csdma_channel
//            +---+---+     +---+---+     +---+---+     +---+---+   (desc-walk FSM + 16x64 buf)
//                |  req / data / resp      |             |
//            +---v-------------v-----------v-------------v---+
//            | csdma_arbiter (round-robin) + csdma_axi_master |
//            +------------------------+-----------------------+
//                                     v
//                   AXI4 master (40-bit addr, 64-bit data, INCR <= 16)

module csdma_top
  import csdma_pkg::*;
(
  input  logic                  clk,
  input  logic                  rst_n,

  // AXI4-Lite slave: register window
  input  logic                  s_axil_awvalid,
  output logic                  s_axil_awready,
  input  logic [REG_AW-1:0]     s_axil_awaddr,
  input  logic                  s_axil_wvalid,
  output logic                  s_axil_wready,
  input  logic [31:0]           s_axil_wdata,
  input  logic [3:0]            s_axil_wstrb,
  output logic                  s_axil_bvalid,
  input  logic                  s_axil_bready,
  output logic [1:0]            s_axil_bresp,
  input  logic                  s_axil_arvalid,
  output logic                  s_axil_arready,
  input  logic [REG_AW-1:0]     s_axil_araddr,
  output logic                  s_axil_rvalid,
  input  logic                  s_axil_rready,
  output logic [31:0]           s_axil_rdata,
  output logic [1:0]            s_axil_rresp,

  // AXI4 master: data mover
  output logic                  m_axi_arvalid,
  input  logic                  m_axi_arready,
  output logic [ADDR_BITS-1:0]  m_axi_araddr,
  output logic [7:0]            m_axi_arlen,
  output logic [2:0]            m_axi_arsize,
  output logic [1:0]            m_axi_arburst,
  output logic [0:0]            m_axi_aruser,
  input  logic                  m_axi_rvalid,
  output logic                  m_axi_rready,
  input  logic [DATA_W-1:0]     m_axi_rdata,
  input  logic [1:0]            m_axi_rresp,
  input  logic                  m_axi_rlast,
  output logic                  m_axi_awvalid,
  input  logic                  m_axi_awready,
  output logic [ADDR_BITS-1:0]  m_axi_awaddr,
  output logic [7:0]            m_axi_awlen,
  output logic [2:0]            m_axi_awsize,
  output logic [1:0]            m_axi_awburst,
  output logic [0:0]            m_axi_awuser,
  output logic                  m_axi_wvalid,
  input  logic                  m_axi_wready,
  output logic [DATA_W-1:0]     m_axi_wdata,
  output logic [STRB_W-1:0]     m_axi_wstrb,
  output logic                  m_axi_wlast,
  input  logic                  m_axi_bvalid,
  output logic                  m_axi_bready,
  input  logic [1:0]            m_axi_bresp,

  // Interrupts, level-high, one per channel
  output logic [NUM_CH-1:0]     irq,

  // Debug read port: combinational register peek for verification backdoor reads (tie
  // dbg_raddr to 0 when unused). Same read function as the AXI4-Lite slave.
  input  logic [REG_AW-1:0]     dbg_raddr,
  output logic [31:0]           dbg_rdata
);

  // Register block <-> channels
  logic                             soft_rst;
  logic [NUM_CH-1:0]                ch_desc_irq_all;
  logic [NUM_CH-1:0][2:0]           ch_burst;
  logic [NUM_CH-1:0][ADDR_BITS-1:0] ch_head;
  logic [NUM_CH-1:0]                ch_start_wr, ch_abort_wr;
  ch_status_t [NUM_CH-1:0]          ch_status;
  logic [NUM_CH-1:0]                ch_busy_ev;
  logic [NUM_CH-1:0]                ev_done, ev_desc, ev_err;
  logic [NUM_CH-1:0][7:0]           ev_bytes;
  logic [NUM_CH-1:0][63:0]          ev_cycles;

  // Channels <-> arbiter / bus master. The request vector and grant are public so the
  // testbench can check round-robin order against a reference model.
  logic [NUM_CH-1:0]                arb_req /*verilator public_flat_rd*/;
  logic                             arb_gnt_valid /*verilator public_flat_rd*/;
  logic [CH_W-1:0]                  arb_gnt_idx /*verilator public_flat_rd*/;
  logic                             arb_accept /*verilator public_flat_rd*/;
  bus_req_t [NUM_CH-1:0]            ch_req;
  logic [NUM_CH-1:0]                ch_kill;
  logic [NUM_CH-1:0]                ch_req_ready;
  logic [NUM_CH-1:0]                ch_rd_valid;
  logic [DATA_W-1:0]                rd_data;
  logic                             rd_err, rd_last;
  logic [MAX_BURST_LOG2-1:0]        wr_idx;
  logic [NUM_CH-1:0][DATA_W-1:0]    ch_wr_data;
  logic [NUM_CH-1:0]                ch_wr_resp_valid;
  logic                             wr_err;

  // Per-channel BUSY, public for the vector runner's time model (docs/CONTRACT.md: register
  // ops are free while the whole engine is idle). Observation only.
  logic [NUM_CH-1:0]                ch_busy /*verilator public_flat_rd*/;
  always_comb for (int n = 0; n < NUM_CH; n++) ch_busy[n] = ch_status[n].busy;
  // The bus master has a burst in flight, including a leftover burst draining after an ABORT
  // or soft reset (spec 5.2). Observation only, for the same time model.
  logic                             axi_busy /*verilator public_flat_rd*/;

  csdma_regs u_regs (
    .clk, .rst_n,
    .s_axil_awvalid, .s_axil_awready, .s_axil_awaddr,
    .s_axil_wvalid,  .s_axil_wready,  .s_axil_wdata, .s_axil_wstrb,
    .s_axil_bvalid,  .s_axil_bready,  .s_axil_bresp,
    .s_axil_arvalid, .s_axil_arready, .s_axil_araddr,
    .s_axil_rvalid,  .s_axil_rready,  .s_axil_rdata, .s_axil_rresp,
    .soft_rst,
    .ch_desc_irq_all, .ch_burst, .ch_head, .ch_start_wr, .ch_abort_wr,
    .ch_status, .ch_busy_ev, .ev_done, .ev_desc, .ev_err, .ev_bytes, .ev_cycles,
    .irq,
    .dbg_raddr, .dbg_rdata
  );

  for (genvar n = 0; n < NUM_CH; n++) begin : g_ch
    csdma_channel u_ch (
      .clk, .rst_n, .soft_rst,
      .cfg_desc_irq_all (ch_desc_irq_all[n]),
      .cfg_burst        (ch_burst[n]),
      .cfg_head         (ch_head[n]),
      .start_wr         (ch_start_wr[n]),
      .abort_wr         (ch_abort_wr[n]),
      .status           (ch_status[n]),
      .busy_ev          (ch_busy_ev[n]),
      .ev_done          (ev_done[n]),
      .ev_desc          (ev_desc[n]),
      .ev_err           (ev_err[n]),
      .ev_bytes         (ev_bytes[n]),
      .ev_cycles        (ev_cycles[n]),
      .req_valid        (arb_req[n]),
      .req              (ch_req[n]),
      .req_ready        (ch_req_ready[n]),
      .kill             (ch_kill[n]),
      .rd_valid         (ch_rd_valid[n]),
      .rd_data, .rd_err, .rd_last,
      .wr_idx,
      .wr_data          (ch_wr_data[n]),
      .wr_resp_valid    (ch_wr_resp_valid[n]),
      .wr_err
    );
  end

  csdma_arbiter #(.N(NUM_CH)) u_arb (
    .clk, .rst_n, .soft_rst,
    .req       (arb_req),
    .accept    (arb_accept),
    .gnt_valid (arb_gnt_valid),
    .gnt_idx   (arb_gnt_idx)
  );

  csdma_axi_master u_axi (
    .clk, .rst_n,
    .ch_req, .ch_kill, .ch_req_ready, .ch_rd_valid,
    .rd_data, .rd_err, .rd_last, .wr_idx, .ch_wr_data, .ch_wr_resp_valid, .wr_err,
    .gnt_valid (arb_gnt_valid),
    .gnt_idx   (arb_gnt_idx),
    .accept    (arb_accept),
    .bus_busy  (axi_busy),
    .m_axi_arvalid, .m_axi_arready, .m_axi_araddr, .m_axi_arlen, .m_axi_arsize,
    .m_axi_arburst, .m_axi_aruser,
    .m_axi_rvalid, .m_axi_rready, .m_axi_rdata, .m_axi_rresp, .m_axi_rlast,
    .m_axi_awvalid, .m_axi_awready, .m_axi_awaddr, .m_axi_awlen, .m_axi_awsize,
    .m_axi_awburst, .m_axi_awuser,
    .m_axi_wvalid, .m_axi_wready, .m_axi_wdata, .m_axi_wstrb, .m_axi_wlast,
    .m_axi_bvalid, .m_axi_bready, .m_axi_bresp
  );

endmodule
