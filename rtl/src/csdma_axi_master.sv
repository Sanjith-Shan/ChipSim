// SPDX-License-Identifier: MIT
//
// csdma_axi_master: the single AXI4 master port shared by all channels.
//
// * One burst on the bus at a time. A burst owns the bus from its address phase to its last
//   read beat (reads) or its write response (writes), so the bus occupancy of a burst is
//   exactly LAT_RD + b or LAT_WR + b cycles (spec 5.1, 5.2).
// * Zero issue bubble: in a cycle where the bus is free, the arbiter's winner is put on
//   AR / AW+W combinationally (from channel and arbiter flops only, never from AXI inputs).
//   From the next cycle on the request is held in a local copy, so the AXI payload stays
//   stable even if the channel is aborted while its address phase is stalled.
// * INCR bursts of 1..16 beats of 8 bytes, single ID (ID signals omitted, i.e. 0).
// * An abort or soft reset cannot recall a burst that is already on the bus: AXI has no
//   cancel. Such an orphaned burst runs to completion with WSTRB = 0 on every write beat not
//   yet presented, and its read data and responses are dropped.
// * AxUSER[0] carries `addr_hi_nz`: the 64-bit address had bits above ADDR_BITS set. The
//   platform interconnect answers such a burst with DECERR (spec section 3).

module csdma_axi_master
  import csdma_pkg::*;
(
  input  logic                          clk,
  input  logic                          rst_n,

  // Channels
  input  bus_req_t [NUM_CH-1:0]         ch_req,
  input  logic     [NUM_CH-1:0]         ch_kill,
  output logic     [NUM_CH-1:0]         ch_req_ready,
  output logic     [NUM_CH-1:0]         ch_rd_valid,
  output logic     [DATA_W-1:0]         rd_data,
  output logic                          rd_err,
  output logic                          rd_last,
  output logic     [MAX_BURST_LOG2-1:0] wr_idx,
  input  logic     [NUM_CH-1:0][DATA_W-1:0] ch_wr_data,
  output logic     [NUM_CH-1:0]         ch_wr_resp_valid,
  output logic                          wr_err,

  // Arbiter
  input  logic                          gnt_valid,
  input  logic     [CH_W-1:0]           gnt_idx,
  output logic                          accept,
  output logic                          bus_busy,   // a burst (possibly orphaned) is in flight

  // AXI4 master: read address
  output logic                          m_axi_arvalid,
  input  logic                          m_axi_arready,
  output logic     [ADDR_BITS-1:0]      m_axi_araddr,
  output logic     [7:0]                m_axi_arlen,
  output logic     [2:0]                m_axi_arsize,
  output logic     [1:0]                m_axi_arburst,
  output logic     [0:0]                m_axi_aruser,
  // read data
  input  logic                          m_axi_rvalid,
  output logic                          m_axi_rready,
  input  logic     [DATA_W-1:0]         m_axi_rdata,
  input  logic     [1:0]                m_axi_rresp,
  input  logic                          m_axi_rlast,
  // write address
  output logic                          m_axi_awvalid,
  input  logic                          m_axi_awready,
  output logic     [ADDR_BITS-1:0]      m_axi_awaddr,
  output logic     [7:0]                m_axi_awlen,
  output logic     [2:0]                m_axi_awsize,
  output logic     [1:0]                m_axi_awburst,
  output logic     [0:0]                m_axi_awuser,
  // write data
  output logic                          m_axi_wvalid,
  input  logic                          m_axi_wready,
  output logic     [DATA_W-1:0]         m_axi_wdata,
  output logic     [STRB_W-1:0]         m_axi_wstrb,
  output logic                          m_axi_wlast,
  // write response
  input  logic                          m_axi_bvalid,
  output logic                          m_axi_bready,
  input  logic     [1:0]                m_axi_bresp
);

  // ---------------------------------------------------------------------------------------
  // State of the burst in flight
  // ---------------------------------------------------------------------------------------
  logic                       busy_q;     // a burst owns the bus
  logic                       wr_q;       // ... and it is a write
  logic [CH_W-1:0]            own_q;      // owning channel
  bus_req_t                   lat_q;      // held copy of the request
  logic                       kill_q;     // owner was aborted/reset: orphaned burst
  logic                       wkill_q;    // zero WSTRB on the next beat presented
  logic                       ar_pend_q;  // AR not yet accepted
  logic                       aw_pend_q;  // AW not yet accepted
  logic                       w_done_q;   // all W beats accepted
  logic [MAX_BURST_LOG2-1:0]  w_cnt_q;    // W beats accepted so far

  // ---------------------------------------------------------------------------------------
  // Current request: straight from the winner in the issue cycle, else the held copy
  // ---------------------------------------------------------------------------------------
  logic                       issue;
  bus_req_t                   cur;
  logic [CH_W-1:0]            cur_own;
  logic [MAX_BURST_LOG2-1:0]  w_beat;
  logic                       w_hs, r_fire, b_fire;

  assign issue   = !busy_q && gnt_valid;
  assign cur     = issue ? ch_req[gnt_idx] : lat_q;
  assign cur_own = issue ? gnt_idx : own_q;
  assign accept  = issue;
  assign bus_busy = busy_q;

  always_comb begin
    ch_req_ready = '0;
    if (issue) ch_req_ready[gnt_idx] = 1'b1;
  end

  // Read address
  assign m_axi_arvalid = issue ? !cur.write : (busy_q && !wr_q && ar_pend_q);
  assign m_axi_araddr  = cur.addr;
  assign m_axi_arlen   = 8'(cur.len);
  assign m_axi_arsize  = AXI_SIZE_8B;
  assign m_axi_arburst = AXI_BURST_INCR;
  assign m_axi_aruser  = cur.addr_hi_nz;

  // Write address and data
  assign w_beat        = issue ? '0 : w_cnt_q;
  assign wr_idx        = w_beat;
  assign m_axi_awvalid = issue ? cur.write : (busy_q && wr_q && aw_pend_q);
  assign m_axi_awaddr  = cur.addr;
  assign m_axi_awlen   = 8'(cur.len);
  assign m_axi_awsize  = AXI_SIZE_8B;
  assign m_axi_awburst = AXI_BURST_INCR;
  assign m_axi_awuser  = cur.addr_hi_nz;
  assign m_axi_wvalid  = issue ? cur.write : (busy_q && wr_q && !w_done_q);
  assign m_axi_wlast   = (w_beat == cur.len);
  assign m_axi_wdata   = ch_wr_data[cur_own];
  assign m_axi_wstrb   = (!issue && wkill_q) ? '0 : (m_axi_wlast ? cur.last_strb : '1);
  assign w_hs          = m_axi_wvalid && m_axi_wready;

  // Responses: always accepted, routed to the owner unless the burst is orphaned.
  assign m_axi_rready  = 1'b1;
  assign m_axi_bready  = 1'b1;
  assign r_fire        = busy_q && !wr_q && m_axi_rvalid;
  assign b_fire        = busy_q &&  wr_q && m_axi_bvalid;
  assign rd_data       = m_axi_rdata;
  assign rd_err        = (m_axi_rresp == AXI_RESP_SLVERR) || (m_axi_rresp == AXI_RESP_DECERR);
  assign rd_last       = m_axi_rlast;
  assign wr_err        = (m_axi_bresp == AXI_RESP_SLVERR) || (m_axi_bresp == AXI_RESP_DECERR);

  always_comb begin
    ch_rd_valid      = '0;
    ch_wr_resp_valid = '0;
    ch_rd_valid[own_q]      = r_fire && !kill_q;
    ch_wr_resp_valid[own_q] = b_fire && !kill_q;
  end

  // ---------------------------------------------------------------------------------------
  // Sequential
  // ---------------------------------------------------------------------------------------
  logic kill_next;
  assign kill_next = issue ? ch_kill[gnt_idx] : (kill_q || ch_kill[own_q]);

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      busy_q    <= 1'b0;
      wr_q      <= 1'b0;
      own_q     <= '0;
      lat_q     <= '0;
      kill_q    <= 1'b0;
      wkill_q   <= 1'b0;
      ar_pend_q <= 1'b0;
      aw_pend_q <= 1'b0;
      w_done_q  <= 1'b0;
      w_cnt_q   <= '0;
    end else if (issue) begin
      busy_q    <= 1'b1;
      wr_q      <= cur.write;
      own_q     <= gnt_idx;
      lat_q     <= cur;
      kill_q    <= kill_next;
      // A stalled first beat must keep its strobes; any later beat sees the kill.
      wkill_q   <= kill_next && !(m_axi_wvalid && !m_axi_wready);
      ar_pend_q <= !cur.write && !m_axi_arready;
      aw_pend_q <=  cur.write && !m_axi_awready;
      w_cnt_q   <= w_hs ? MAX_BURST_LOG2'(1) : '0;
      w_done_q  <= !cur.write || (w_hs && m_axi_wlast);
    end else if (busy_q) begin
      kill_q <= kill_next;
      if (!(m_axi_wvalid && !m_axi_wready)) wkill_q <= kill_next;
      if (m_axi_arvalid && m_axi_arready) ar_pend_q <= 1'b0;
      if (m_axi_awvalid && m_axi_awready) aw_pend_q <= 1'b0;
      if (w_hs) begin
        w_cnt_q <= w_cnt_q + 1'b1;
        if (m_axi_wlast) w_done_q <= 1'b1;
      end
      if ((r_fire && m_axi_rlast) || b_fire) busy_q <= 1'b0;
    end
  end

  // ---------------------------------------------------------------------------------------
  // Assertions: AXI protocol and spec invariants
  // ---------------------------------------------------------------------------------------
`ifndef SYNTHESIS
  // Handshake stability: once VALID is high it stays high, with a stable payload, until READY.
  a_ar_stable: assert property (@(posedge clk) disable iff (!rst_n)
    (m_axi_arvalid && !m_axi_arready) |=>
      (m_axi_arvalid && $stable(m_axi_araddr) && $stable(m_axi_arlen) && $stable(m_axi_aruser)));
  a_aw_stable: assert property (@(posedge clk) disable iff (!rst_n)
    (m_axi_awvalid && !m_axi_awready) |=>
      (m_axi_awvalid && $stable(m_axi_awaddr) && $stable(m_axi_awlen) && $stable(m_axi_awuser)));
  a_w_stable: assert property (@(posedge clk) disable iff (!rst_n)
    (m_axi_wvalid && !m_axi_wready) |=>
      (m_axi_wvalid && $stable(m_axi_wdata) && $stable(m_axi_wstrb) && $stable(m_axi_wlast)));

  // No burst crosses a 4 KiB boundary (guaranteed by the chunk rule, spec 4.1).
  a_ar_4k: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_arvalid |-> (13'(m_axi_araddr[11:0]) + ((13'(m_axi_arlen) + 13'd1) << 3) <= 13'(PAGE_BYTES)));
  a_aw_4k: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_awvalid |-> (13'(m_axi_awaddr[11:0]) + ((13'(m_axi_awlen) + 13'd1) << 3) <= 13'(PAGE_BYTES)));

  // Bursts are aligned to the beat size and at most 16 beats.
  a_ar_shape: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_arvalid |-> (m_axi_araddr[2:0] == 3'd0 && m_axi_arlen < 8'(MAX_BEATS)));
  a_aw_shape: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_awvalid |-> (m_axi_awaddr[2:0] == 3'd0 && m_axi_awlen < 8'(MAX_BEATS)));

  // Never a read and a write address phase at once.
  a_one_dir: assert property (@(posedge clk) disable iff (!rst_n)
    !(m_axi_arvalid && m_axi_awvalid));

  // Responses only for an outstanding burst, and only after its address (and data) phase.
  a_r_expected: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_rvalid |-> (busy_q && !wr_q && !ar_pend_q));
  a_b_expected: assert property (@(posedge clk) disable iff (!rst_n)
    m_axi_bvalid |-> (busy_q && wr_q && !aw_pend_q && w_done_q));

  // At most one burst on the bus: count address handshakes minus completions.
  logic [1:0] outstanding_q;
  always_ff @(posedge clk) begin
    if (!rst_n) outstanding_q <= '0;
    else outstanding_q <= outstanding_q
                          + 2'((m_axi_arvalid && m_axi_arready) || (m_axi_awvalid && m_axi_awready))
                          - 2'((m_axi_rvalid && m_axi_rready && m_axi_rlast)
                               || (m_axi_bvalid && m_axi_bready));
  end
  a_one_burst: assert property (@(posedge clk) disable iff (!rst_n)
    outstanding_q <= 2'd1);

  // A new burst is only issued while no other burst holds the bus.
  a_issue_idle: assert property (@(posedge clk) disable iff (!rst_n)
    (m_axi_arvalid || m_axi_awvalid) |-> (issue || busy_q));
`endif

endmodule
