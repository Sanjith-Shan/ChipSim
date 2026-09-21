// SPDX-License-Identifier: MIT
//
// csdma_regs: AXI4-Lite slave and register file (spec section 2).
//
// * Write: AW and W are taken together in one cycle (READY waits for both VALIDs, which AXI
//   allows), the register is updated on that edge, BRESP follows one cycle later.
// * Read: AR is taken when the read-data register is free, RDATA is registered on that edge.
// * Only aligned 32-bit accesses are defined: WSTRB != 4'hF or a misaligned address is
//   answered with SLVERR and has no effect.
// * A register write acts on the edge that accepts it. START / ABORT / SOFT_RESET leave this
//   block as one-cycle strobes on that edge, so the channel FSM reacts on the same edge
//   (spec 5.1: "the first fetch begins at the instant of the START write").
// * IRQ_STATUS: a hardware set and a software W1C of the same bit on the same edge: set wins.

module csdma_regs
  import csdma_pkg::*;
(
  input  logic                         clk,
  input  logic                         rst_n,

  // AXI4-Lite slave
  input  logic                         s_axil_awvalid,
  output logic                         s_axil_awready,
  input  logic [REG_AW-1:0]            s_axil_awaddr,
  input  logic                         s_axil_wvalid,
  output logic                         s_axil_wready,
  input  logic [31:0]                  s_axil_wdata,
  input  logic [3:0]                   s_axil_wstrb,
  output logic                         s_axil_bvalid,
  input  logic                         s_axil_bready,
  output logic [1:0]                   s_axil_bresp,
  input  logic                         s_axil_arvalid,
  output logic                         s_axil_arready,
  input  logic [REG_AW-1:0]            s_axil_araddr,
  output logic                         s_axil_rvalid,
  input  logic                         s_axil_rready,
  output logic [31:0]                  s_axil_rdata,
  output logic [1:0]                   s_axil_rresp,

  // Block control
  output logic                         soft_rst,

  // Per-channel configuration (CTRL fields: values after this edge's write) and strobes
  output logic [NUM_CH-1:0]            ch_desc_irq_all,
  output logic [NUM_CH-1:0][2:0]       ch_burst,
  output logic [NUM_CH-1:0][ADDR_BITS-1:0] ch_head,
  output logic [NUM_CH-1:0]            ch_start_wr,
  output logic [NUM_CH-1:0]            ch_abort_wr,

  // Per-channel status and events
  input  ch_status_t [NUM_CH-1:0]      ch_status,
  input  logic [NUM_CH-1:0]            ch_busy_ev,
  input  logic [NUM_CH-1:0]            ev_done,
  input  logic [NUM_CH-1:0]            ev_desc,
  input  logic [NUM_CH-1:0]            ev_err,
  input  logic [NUM_CH-1:0][7:0]       ev_bytes,
  input  logic [NUM_CH-1:0][63:0]      ev_cycles,

  // Interrupt lines, level-high, one per channel
  output logic [NUM_CH-1:0]            irq,

  // Debug read port (zero-time register peek, see below)
  input  logic [REG_AW-1:0]            dbg_raddr,
  output logic [31:0]                  dbg_rdata
);

  // ---------------------------------------------------------------------------------------
  // Registers
  // ---------------------------------------------------------------------------------------
  logic [31:0]                     irq_status_q;
  logic [31:0]                     irq_mask_q;
  logic [63:0]                     perf_cycles_q;
  logic [63:0]                     perf_bytes_q;
  logic [NUM_CH-1:0]               enable_q;
  logic [NUM_CH-1:0]               desc_irq_all_q;
  logic [NUM_CH-1:0][2:0]          burst_q;
  logic [NUM_CH-1:0][ADDR_BITS-1:0] head_q;

  // ---------------------------------------------------------------------------------------
  // AXI4-Lite write channel
  // ---------------------------------------------------------------------------------------
  logic        b_free, wr_fire, wr_ok;
  logic [REG_AW-1:0] wr_off;

  assign b_free         = !s_axil_bvalid || s_axil_bready;
  assign s_axil_awready = s_axil_wvalid  && b_free;
  assign s_axil_wready  = s_axil_awvalid && b_free;
  assign wr_fire        = s_axil_awvalid && s_axil_wvalid && b_free;
  assign wr_ok          = (s_axil_wstrb == 4'hF) && (s_axil_awaddr[1:0] == 2'b00);
  assign wr_off         = s_axil_awaddr;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      s_axil_bvalid <= 1'b0;
      s_axil_bresp  <= AXI_RESP_OKAY;
    end else if (wr_fire) begin
      s_axil_bvalid <= 1'b1;
      s_axil_bresp  <= wr_ok ? AXI_RESP_OKAY : AXI_RESP_SLVERR;
    end else if (s_axil_bready) begin
      s_axil_bvalid <= 1'b0;
    end
  end

  // Write decode
  logic              we;            // a legal register write is applied on this edge
  logic              we_global;
  logic              we_ch;
  logic [CH_W-1:0]   we_ch_idx;
  logic [5:0]        we_ch_reg;

  assign we        = wr_fire && wr_ok;
  assign we_global = we && (wr_off[11:8] == 4'h0);
  assign we_ch     = we && (wr_off[11:8] == CH_REGION);
  assign we_ch_idx = wr_off[7:6];
  assign we_ch_reg = wr_off[5:0];

  assign soft_rst  = we_global && (wr_off == REG_SOFT_RESET) && s_axil_wdata[0];

  // Channel control: the CH_CTRL fields are "stored first" (spec 2.2), so the channel sees
  // the post-write ENABLE / BURST on the same edge as the START strobe.
  logic [NUM_CH-1:0]                enable_d;
  logic [NUM_CH-1:0]                desc_irq_all_d;
  logic [NUM_CH-1:0][2:0]           burst_d;
  logic [NUM_CH-1:0][ADDR_BITS-1:0] head_d;

  always_comb begin
    enable_d       = enable_q;
    desc_irq_all_d = desc_irq_all_q;
    burst_d        = burst_q;
    ch_start_wr    = '0;
    ch_abort_wr    = '0;
    for (int n = 0; n < NUM_CH; n++) begin
      if (we_ch && we_ch_idx == CH_W'(n) && we_ch_reg == CH_CTRL) begin
        enable_d[n]       = s_axil_wdata[CTRL_ENABLE];
        desc_irq_all_d[n] = s_axil_wdata[CTRL_DESC_IRQ_ALL];
        burst_d[n]        = s_axil_wdata[CTRL_BURST_LSB +: 3];
        ch_abort_wr[n]    = s_axil_wdata[CTRL_ABORT];
        ch_start_wr[n]    = s_axil_wdata[CTRL_START] && s_axil_wdata[CTRL_ENABLE];
      end
    end
  end

  // CH_DESC_LO/HI writes are ignored while BUSY. A START cannot arrive on the same edge as a
  // DESC write (one register write per edge), so the channel uses the registered head.
  always_comb begin
    head_d = head_q;
    for (int n = 0; n < NUM_CH; n++) begin
      if (we_ch && we_ch_idx == CH_W'(n) && !ch_busy_ev[n]) begin
        if (we_ch_reg == CH_DESC_LO) head_d[n][31:0]           = s_axil_wdata;
        if (we_ch_reg == CH_DESC_HI) head_d[n][ADDR_BITS-1:32] = s_axil_wdata[ADDR_BITS-33:0];
      end
    end
  end

  assign ch_desc_irq_all = desc_irq_all_d;
  assign ch_burst        = burst_d;
  assign ch_head         = head_q;

  // IRQ_STATUS: hardware sets win over a W1C on the same edge.
  logic [31:0] irq_set, irq_clr;
  logic [63:0] add_cycles;
  logic [63:0] add_bytes;

  always_comb begin
    irq_set    = '0;
    add_cycles = '0;
    add_bytes  = '0;
    for (int n = 0; n < NUM_CH; n++) begin
      irq_set[IRQ_DONE_LSB + n] = ev_done[n];
      irq_set[IRQ_DESC_LSB + n] = ev_desc[n];
      irq_set[IRQ_ERR_LSB  + n] = ev_err[n];
      add_cycles = add_cycles + ev_cycles[n];
      add_bytes  = add_bytes  + 64'(ev_bytes[n]);
    end
    irq_clr = (we_global && wr_off == REG_IRQ_STATUS) ? (s_axil_wdata & IRQ_VALID) : '0;
  end

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      irq_status_q   <= '0;
      irq_mask_q     <= '0;
      perf_cycles_q  <= '0;
      perf_bytes_q   <= '0;
      enable_q       <= '0;
      desc_irq_all_q <= '0;
      burst_q        <= '0;
      head_q         <= '0;
    end else if (soft_rst) begin
      irq_status_q   <= '0;
      irq_mask_q     <= '0;
      perf_cycles_q  <= '0;
      perf_bytes_q   <= '0;
      enable_q       <= '0;
      desc_irq_all_q <= '0;
      burst_q        <= '0;
      head_q         <= '0;
    end else begin
      irq_status_q   <= (irq_status_q & ~irq_clr) | irq_set;
      if (we_global && wr_off == REG_IRQ_MASK) irq_mask_q <= s_axil_wdata & IRQ_VALID;
      perf_cycles_q  <= perf_cycles_q + add_cycles;
      perf_bytes_q   <= perf_bytes_q + add_bytes;
      enable_q       <= enable_d;
      desc_irq_all_q <= desc_irq_all_d;
      burst_q        <= burst_d;
      head_q         <= head_d;
    end
  end

  // Interrupt line n = |(IRQ_STATUS & IRQ_MASK & {ERR[n], DESC[n], DONE[n]})
  logic [31:0] irq_pending;
  assign irq_pending = irq_status_q & irq_mask_q;
  always_comb begin
    for (int n = 0; n < NUM_CH; n++) begin
      irq[n] = irq_pending[IRQ_DONE_LSB + n] | irq_pending[IRQ_DESC_LSB + n]
             | irq_pending[IRQ_ERR_LSB + n];
    end
  end

  // ---------------------------------------------------------------------------------------
  // AXI4-Lite read channel
  // ---------------------------------------------------------------------------------------
  logic        rd_fire;
  logic [31:0] rd_val;
  logic        rd_ok;

  assign s_axil_arready = !s_axil_rvalid || s_axil_rready;
  assign rd_fire        = s_axil_arvalid && s_axil_arready;
  assign rd_ok          = (s_axil_araddr[1:0] == 2'b00);

  // Register read value at offset `a`, from the current register state. Used by the AXI4-Lite
  // read channel and by the debug read port, so both always agree.
  function automatic logic [31:0] reg_read(input logic [REG_AW-1:0] a);
    logic [CH_W-1:0] n;
    ch_status_t      st;
    logic [31:0]     v;
    n  = a[7:6];
    st = ch_status[n];
    v  = '0;
    if (a[11:8] == 4'h0) begin
      unique case (a)
        REG_ID:             v = ID_VALUE;
        REG_VERSION:        v = VERSION_VALUE;
        REG_CAPS:           v = CAPS_VALUE;
        REG_IRQ_STATUS:     v = irq_status_q;
        REG_IRQ_MASK:       v = irq_mask_q;
        REG_PERF_CYCLES_LO: v = perf_cycles_q[31:0];
        REG_PERF_CYCLES_HI: v = perf_cycles_q[63:32];
        REG_PERF_BYTES_LO:  v = perf_bytes_q[31:0];
        REG_PERF_BYTES_HI:  v = perf_bytes_q[63:32];
        default:            v = '0;   // SOFT_RESET reads 0; unlisted offsets RAZ
      endcase
    end else if (a[11:8] == CH_REGION) begin
      unique case (a[5:0])
        CH_CTRL:        v = 32'({burst_q[n], 3'b000, desc_irq_all_q[n], 3'b000, enable_q[n]});
        CH_STATUS:      v = 32'({st.err_code, 5'b00000, st.error, st.done, st.busy});
        CH_DESC_LO:     v = head_q[n][31:0];
        CH_DESC_HI:     v = 32'(head_q[n][ADDR_BITS-1:32]);
        CH_CUR_DESC_LO: v = st.cur_desc[31:0];
        CH_CUR_DESC_HI: v = st.cur_desc[63:32];
        CH_BYTES_DONE:  v = st.bytes_done;
        CH_DESC_COUNT:  v = 32'(st.desc_count);
        default:        v = '0;
      endcase
    end
    return v;
  endfunction

  assign rd_val = reg_read(s_axil_araddr);

  // Debug read port: the value an AXI4-Lite read of `dbg_raddr` would return if sampled now,
  // with no bus cycle and no side effect (no register has read side effects). It exists for
  // zero-time "backdoor" reads by a verification environment; tie dbg_raddr to 0 otherwise.
  assign dbg_rdata = (dbg_raddr[1:0] == 2'b00) ? reg_read(dbg_raddr) : 32'd0;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      s_axil_rvalid <= 1'b0;
      s_axil_rdata  <= '0;
      s_axil_rresp  <= AXI_RESP_OKAY;
    end else if (rd_fire) begin
      s_axil_rvalid <= 1'b1;
      s_axil_rdata  <= rd_ok ? rd_val : '0;
      s_axil_rresp  <= rd_ok ? AXI_RESP_OKAY : AXI_RESP_SLVERR;
    end else if (s_axil_rready) begin
      s_axil_rvalid <= 1'b0;
    end
  end

  // ---------------------------------------------------------------------------------------
  // Assertions
  // ---------------------------------------------------------------------------------------
`ifndef SYNTHESIS
  // Interrupt line equation of spec 2.1, written out independently of the logic above.
  for (genvar n = 0; n < NUM_CH; n++) begin : g_irq_chk
    a_irq_eq: assert property (@(posedge clk) disable iff (!rst_n)
      irq[n] == (((irq_status_q & irq_mask_q)
                  & ((32'd1 << n) | (32'd1 << (8 + n)) | (32'd1 << (16 + n)))) != 32'd0));
  end

  // Reserved bits of IRQ_STATUS / IRQ_MASK stay zero.
  a_irq_reserved: assert property (@(posedge clk) disable iff (!rst_n)
    ((irq_status_q | irq_mask_q) & ~IRQ_VALID) == '0);

  // AXI4-Lite slave outputs hold until accepted.
  a_b_stable: assert property (@(posedge clk) disable iff (!rst_n)
    (s_axil_bvalid && !s_axil_bready) |=> (s_axil_bvalid && $stable(s_axil_bresp)));
  a_r_stable: assert property (@(posedge clk) disable iff (!rst_n)
    (s_axil_rvalid && !s_axil_rready) |=> (s_axil_rvalid && $stable(s_axil_rdata)));
`endif

endmodule
