// SPDX-License-Identifier: MIT
//
// csdma_channel: one DMA channel, the descriptor-walk FSM of spec section 4.
//
//   IDLE --START--> FETCH_REQ -> FETCH_DATA -> DECODE -> RD_REQ -> RD_DATA -> WR_REQ -> WR_RESP
//                      ^                                   ^                               |
//                      |                                   +------- next chunk ------------+
//                      +------------------------------- next descriptor -------------------+
//
// Timing (section 5.1) is met by construction:
//   * every *_REQ state presents its burst request in the cycle right after the previous step
//     ended, and the bus master puts it on the bus in that same cycle (no issue bubble);
//   * DECODE lasts exactly T_DEC cycles;
//   * a chunk completes on the edge that samples the write response.
//
// Ordering inside one clock edge (a register write and an internal event on the same edge):
// internal events (bus responses, decode end) are applied first, then ABORT, then START.
// This is the "a register write sees the state after this instant's events" reading of the
// spec; see docs/bugs/rtl.md.
//
// The chunk data buffer is per channel (MAX_BEATS x 64 bit): the read and the write burst of a
// chunk are separate bus bursts and another channel may own the bus between them (5.2).

module csdma_channel
  import csdma_pkg::*;
(
  input  logic                       clk,
  input  logic                       rst_n,
  input  logic                       soft_rst,     // SOFT_RESET.RST strobe: back to reset state

  // Configuration and control strobes from the register block
  input  logic                       cfg_desc_irq_all,
  input  logic [2:0]                 cfg_burst,    // CTRL.BURST including this edge's write
  input  logic [ADDR_BITS-1:0]       cfg_head,     // CH_DESC_HI:LO (registered)
  input  logic                       start_wr,     // CTRL write with START=1 and ENABLE=1
  input  logic                       abort_wr,     // CTRL write with ABORT=1

  // Status and events to the register block
  output ch_status_t                 status,
  output logic                       busy_ev,      // BUSY after this edge's internal events
  output logic                       ev_done,      // set IRQ_STATUS.DONE[n] on this edge
  output logic                       ev_desc,      // set IRQ_STATUS.DESC[n]
  output logic                       ev_err,       // set IRQ_STATUS.ERR[n]
  output logic [7:0]                 ev_bytes,     // add to PERF_BYTES on this edge
  output logic [63:0]                ev_cycles,    // add to PERF_CYCLES on this edge

  // Burst requests to the shared bus master
  output logic                       req_valid,
  output bus_req_t                   req,
  input  logic                       req_ready,    // request taken by the bus master
  output logic                       kill,         // drop my in-flight burst (abort/reset)

  // Read data return (only beats that belong to this channel)
  input  logic                       rd_valid,
  input  logic [DATA_W-1:0]          rd_data,
  input  logic                       rd_err,
  input  logic                       rd_last,

  // Write data supply and response
  input  logic [MAX_BURST_LOG2-1:0]  wr_idx,
  output logic [DATA_W-1:0]          wr_data,
  input  logic                       wr_resp_valid,
  input  logic                       wr_err
);

  typedef enum logic [2:0] {
    S_IDLE,
    S_FETCH_REQ,
    S_FETCH_DATA,
    S_DECODE,
    S_RD_REQ,
    S_RD_DATA,
    S_WR_REQ,
    S_WR_RESP
  } state_e;

  localparam int unsigned DEC_W = $clog2(T_DEC + 1);

  // ---------------------------------------------------------------------------------------
  // State
  // ---------------------------------------------------------------------------------------
  state_e                     state_q,   state_d;
  logic [63:0]                cur_q,     cur_d;      // CH_CUR_DESC
  logic [63:0]                src_q,     src_d;      // current source address
  logic [63:0]                dst_q,     dst_d;      // current destination address
  logic [31:0]                rem_q,     rem_d;      // bytes left in this descriptor
  logic [63:0]                next_q,    next_d;     // descriptor `next`
  logic                       f_last_q,  f_last_d;
  logic                       f_irq_q,   f_irq_d;
  logic [2:0]                 burst_q,   burst_d;    // CTRL.BURST sampled at fetch
  logic [MAX_BURST_LOG2-1:0]  beat_q,    beat_d;     // beat index within a read burst
  logic                       berr_q,    berr_d;     // any bad beat seen in this read burst
  logic [DEC_W-1:0]           dec_q,     dec_d;      // decode countdown
  logic                       busy_q,    busy_d;
  logic                       done_q,    done_d;
  logic                       error_q,   error_d;
  err_code_e                  code_q,    code_d;
  logic [31:0]                bytes_q,   bytes_d;    // CH_BYTES_DONE (wraps at 2^32)
  logic [8:0]                 count_q,   count_d;    // CH_DESC_COUNT
  logic [63:0]                cyc_q,     cyc_d;      // cycles since START, minus one

  logic [DATA_W-1:0]          buf_q [MAX_BEATS];     // chunk data, no reset needed

  // ---------------------------------------------------------------------------------------
  // Chunk geometry (section 4.1): n = min(B, rem, 4096 - s%4096, 4096 - d%4096)
  // ---------------------------------------------------------------------------------------
  logic [7:0]  chunk_max;      // B = 8 << min(BURST, 4), 8..128
  logic [12:0] src_room;       // bytes to the next 4 KiB boundary, 1..4096
  logic [12:0] dst_room;
  logic [12:0] page_room;
  logic [7:0]  chunk_n;        // bytes in this chunk, 1..128
  logic [MAX_BURST_LOG2-1:0] chunk_len;  // beats - 1
  logic [STRB_W-1:0]         chunk_strb; // last-beat byte strobe

  always_comb begin
    chunk_max = (burst_q >= 3'(MAX_BURST_LOG2)) ? 8'(8 << MAX_BURST_LOG2) : 8'(8 << burst_q);
    src_room  = 13'(PAGE_BYTES) - {1'b0, src_q[11:0]};
    dst_room  = 13'(PAGE_BYTES) - {1'b0, dst_q[11:0]};
    page_room = (src_room < dst_room) ? src_room : dst_room;
    chunk_n   = chunk_max;
    if ({5'b0, chunk_n} > page_room) chunk_n = page_room[7:0];   // page_room < 128 here
    if ({24'b0, chunk_n} > rem_q)    chunk_n = rem_q[7:0];       // rem_q < 128 here
    chunk_len  = 4'((chunk_n - 8'd1) >> 3);
    chunk_strb = (chunk_n[2:0] == 3'd0) ? '1 : STRB_W'((9'd1 << chunk_n[2:0]) - 9'd1);
  end

  // ---------------------------------------------------------------------------------------
  // Bus request (Moore: a function of the state only)
  // ---------------------------------------------------------------------------------------
  always_comb begin
    req_valid = 1'b0;
    req       = '0;
    unique case (state_q)
      S_FETCH_REQ: begin
        req_valid      = 1'b1;
        req.write      = 1'b0;
        req.addr       = cur_q[ADDR_BITS-1:0];
        req.addr_hi_nz = |cur_q[63:ADDR_BITS];
        req.len        = 4'(FETCH_BEATS - 1);
        req.last_strb  = '1;
      end
      S_RD_REQ: begin
        req_valid      = 1'b1;
        req.write      = 1'b0;
        req.addr       = src_q[ADDR_BITS-1:0];
        req.addr_hi_nz = |src_q[63:ADDR_BITS];
        req.len        = chunk_len;
        req.last_strb  = '1;
      end
      S_WR_REQ: begin
        req_valid      = 1'b1;
        req.write      = 1'b1;
        req.addr       = dst_q[ADDR_BITS-1:0];
        req.addr_hi_nz = |dst_q[63:ADDR_BITS];
        req.len        = chunk_len;
        req.last_strb  = chunk_strb;
      end
      default: ;
    endcase
  end

  assign wr_data = buf_q[wr_idx];

  // ---------------------------------------------------------------------------------------
  // Next-state logic
  // ---------------------------------------------------------------------------------------
  // Section 4.2 steps 2.2 / 2.3: checks made at the instant a descriptor fetch would begin.
  function automatic err_code_e desc_check(input logic [4:0] addr_lo, input logic [8:0] count);
    if (count == 9'(MAX_CHAIN)) return ERR_CHAIN_LEN;
    if (addr_lo != 5'd0)        return ERR_DESC_ALIGN;
    return ERR_NONE;
  endfunction

  always_comb begin
    logic      run_end;    // the running chain ends on this edge ...
    logic      run_fail;   // ... with a failure (else it completed)
    err_code_e run_code;
    logic      go_next;    // move on to descriptor `next`
    err_code_e chk;

    state_d   = state_q;
    cur_d     = cur_q;
    src_d     = src_q;
    dst_d     = dst_q;
    rem_d     = rem_q;
    next_d    = next_q;
    f_last_d  = f_last_q;
    f_irq_d   = f_irq_q;
    burst_d   = burst_q;
    beat_d    = beat_q;
    berr_d    = berr_q;
    dec_d     = dec_q;
    busy_d    = busy_q;
    done_d    = done_q;
    error_d   = error_q;
    code_d    = code_q;
    bytes_d   = bytes_q;
    count_d   = count_q;
    cyc_d     = busy_q ? cyc_q + 64'd1 : cyc_q;
    ev_done   = 1'b0;
    ev_desc   = 1'b0;
    ev_err    = 1'b0;
    ev_bytes  = 8'd0;
    ev_cycles = 64'd0;
    kill      = soft_rst;
    run_end   = 1'b0;
    run_fail  = 1'b0;
    run_code  = ERR_NONE;
    go_next   = 1'b0;
    chk       = ERR_NONE;

    // ---- Phase 1: internal events of this edge ------------------------------------------
    unique case (state_q)
      S_IDLE: ;

      S_FETCH_REQ:
        if (req_ready) begin
          state_d = S_FETCH_DATA;
          beat_d  = '0;
          berr_d  = 1'b0;
        end

      S_FETCH_DATA:
        if (rd_valid) begin
          // The whole descriptor is latched before any data moves (4.2 step 2.4).
          unique case (beat_q[1:0])
            2'd0: src_d = rd_data;
            2'd1: dst_d = rd_data;
            2'd2: begin
              rem_d    = rd_data[31:0];
              f_last_d = rd_data[32 + DESC_F_LAST];
              f_irq_d  = rd_data[32 + DESC_F_IRQ];
            end
            2'd3: next_d = rd_data;
          endcase
          beat_d = beat_q + 1'b1;
          berr_d = berr_q | rd_err;
          if (rd_last) begin
            if (berr_q || rd_err) begin
              run_end  = 1'b1;
              run_fail = 1'b1;
              run_code = ERR_DESC_BUSERR;
            end else begin
              state_d = S_DECODE;
              dec_d   = DEC_W'(T_DEC - 1);
            end
          end
        end

      S_DECODE:
        if (dec_q != '0) begin
          dec_d = dec_q - 1'b1;
        end else if (rem_q == 32'd0) begin                 // ZERO_LEN wins over ADDR_ALIGN
          run_end  = 1'b1;
          run_fail = 1'b1;
          run_code = ERR_ZERO_LEN;
        end else if ((src_q[2:0] | dst_q[2:0]) != 3'd0) begin
          run_end  = 1'b1;
          run_fail = 1'b1;
          run_code = ERR_ADDR_ALIGN;
        end else begin
          state_d = S_RD_REQ;
        end

      S_RD_REQ:
        if (req_ready) begin
          state_d = S_RD_DATA;
          beat_d  = '0;
          berr_d  = 1'b0;
        end

      S_RD_DATA:
        if (rd_valid) begin
          beat_d = beat_q + 1'b1;
          berr_d = berr_q | rd_err;
          if (rd_last) begin
            if (berr_q || rd_err) begin
              run_end  = 1'b1;
              run_fail = 1'b1;
              run_code = ERR_SRC_BUSERR;
            end else begin
              state_d = S_WR_REQ;
            end
          end
        end

      S_WR_REQ:
        if (req_ready) state_d = S_WR_RESP;

      S_WR_RESP:
        if (wr_resp_valid) begin
          if (wr_err) begin
            run_end  = 1'b1;
            run_fail = 1'b1;
            run_code = ERR_DST_BUSERR;
          end else begin
            // Chunk complete: written and counted on this edge.
            ev_bytes = chunk_n;
            bytes_d  = bytes_q + 32'(chunk_n);
            src_d    = src_q + 64'(chunk_n);
            dst_d    = dst_q + 64'(chunk_n);
            rem_d    = rem_q - 32'(chunk_n);
            if (rem_q == 32'(chunk_n)) begin
              // Descriptor complete (4.2 steps 2.7, 2.8).
              count_d = count_q + 1'b1;
              ev_desc = f_irq_q | cfg_desc_irq_all;
              if (f_last_q) run_end = 1'b1;
              else          go_next = 1'b1;
            end else begin
              state_d = S_RD_REQ;
            end
          end
        end

      default: ;
    endcase

    // Next descriptor: CH_CUR_DESC moves to it, then the pre-fetch checks run.
    if (go_next) begin
      cur_d = next_q;
      chk   = desc_check(next_q[4:0], count_q + 1'b1);
      if (chk != ERR_NONE) begin
        run_end  = 1'b1;
        run_fail = 1'b1;
        run_code = chk;
      end else begin
        state_d = S_FETCH_REQ;
        burst_d = cfg_burst;       // BURST is sampled at each descriptor fetch
      end
    end

    busy_ev = busy_q && !run_end;

    // ---- Phase 2: ABORT, honoured only while BUSY ----------------------------------------
    if (abort_wr && busy_ev) begin
      kill     = 1'b1;
      run_end  = 1'b1;
      run_fail = 1'b1;
      run_code = ERR_ABORTED;
    end

    // End of the running chain: done or failed. PERF_CYCLES gets the whole busy time.
    if (run_end) begin
      state_d   = S_IDLE;
      busy_d    = 1'b0;
      done_d    = !run_fail;
      error_d   = run_fail;
      code_d    = run_code;
      ev_done   = !run_fail;
      ev_err    = run_fail;
      ev_cycles = cyc_q + 64'd1;
    end

    // ---- Phase 3: START, honoured only if ENABLE and not BUSY after the ABORT ------------
    if (start_wr && !(busy_q && !run_end)) begin
      done_d  = 1'b0;
      error_d = 1'b0;
      code_d  = ERR_NONE;
      bytes_d = 32'd0;
      count_d = 9'd0;
      cyc_d   = 64'd0;
      cur_d   = {{(64 - ADDR_BITS){1'b0}}, cfg_head};
      chk     = desc_check(cfg_head[4:0], 9'd0);
      if (chk != ERR_NONE) begin
        // Fails at the START instant: never visibly BUSY, adds 0 to PERF_CYCLES.
        state_d = S_IDLE;
        busy_d  = 1'b0;
        error_d = 1'b1;
        code_d  = chk;
        ev_err  = 1'b1;
      end else begin
        state_d = S_FETCH_REQ;
        busy_d  = 1'b1;
        burst_d = cfg_burst;
      end
    end
  end

  // ---------------------------------------------------------------------------------------
  // Registers
  // ---------------------------------------------------------------------------------------
  always_ff @(posedge clk) begin
    if (!rst_n) begin
      state_q  <= S_IDLE;
      cur_q    <= '0;
      src_q    <= '0;
      dst_q    <= '0;
      rem_q    <= '0;
      next_q   <= '0;
      f_last_q <= 1'b0;
      f_irq_q  <= 1'b0;
      burst_q  <= '0;
      beat_q   <= '0;
      berr_q   <= 1'b0;
      dec_q    <= '0;
      busy_q   <= 1'b0;
      done_q   <= 1'b0;
      error_q  <= 1'b0;
      code_q   <= ERR_NONE;
      bytes_q  <= '0;
      count_q  <= '0;
      cyc_q    <= '0;
    end else if (soft_rst) begin
      state_q  <= S_IDLE;
      cur_q    <= '0;
      src_q    <= '0;
      dst_q    <= '0;
      rem_q    <= '0;
      next_q   <= '0;
      f_last_q <= 1'b0;
      f_irq_q  <= 1'b0;
      burst_q  <= '0;
      beat_q   <= '0;
      berr_q   <= 1'b0;
      dec_q    <= '0;
      busy_q   <= 1'b0;
      done_q   <= 1'b0;
      error_q  <= 1'b0;
      code_q   <= ERR_NONE;
      bytes_q  <= '0;
      count_q  <= '0;
      cyc_q    <= '0;
    end else begin
      state_q  <= state_d;
      cur_q    <= cur_d;
      src_q    <= src_d;
      dst_q    <= dst_d;
      rem_q    <= rem_d;
      next_q   <= next_d;
      f_last_q <= f_last_d;
      f_irq_q  <= f_irq_d;
      burst_q  <= burst_d;
      beat_q   <= beat_d;
      berr_q   <= berr_d;
      dec_q    <= dec_d;
      busy_q   <= busy_d;
      done_q   <= done_d;
      error_q  <= error_d;
      code_q   <= code_d;
      bytes_q  <= bytes_d;
      count_q  <= count_d;
      cyc_q    <= cyc_d;
    end
  end

  always_ff @(posedge clk) begin
    if (state_q == S_RD_DATA && rd_valid) buf_q[beat_q] <= rd_data;
  end

  assign status.busy       = busy_q;
  assign status.done       = done_q;
  assign status.error      = error_q;
  assign status.err_code   = code_q;
  assign status.cur_desc   = cur_q;
  assign status.bytes_done = bytes_q;
  assign status.desc_count = count_q;

  // ---------------------------------------------------------------------------------------
  // Assertions (spec invariants)
  // ---------------------------------------------------------------------------------------
`ifndef SYNTHESIS
  // BUSY, DONE and ERROR are mutually exclusive.
  a_status_onehot: assert property (@(posedge clk) disable iff (!rst_n)
    $onehot0({busy_q, done_q, error_q}));

  // ERR_CODE is non-zero exactly when ERROR is set.
  a_err_code: assert property (@(posedge clk) disable iff (!rst_n)
    error_q == (code_q != ERR_NONE));

  // The FSM is outside IDLE exactly while BUSY.
  a_busy_state: assert property (@(posedge clk) disable iff (!rst_n)
    busy_q == (state_q != S_IDLE));

  // A chunk is never empty, never longer than the burst cap, and never crosses 4 KiB on
  // either side (section 4.1). Checked whenever a chunk is in progress.
  a_chunk_geom: assert property (@(posedge clk) disable iff (!rst_n)
    (state_q inside {S_RD_REQ, S_RD_DATA, S_WR_REQ, S_WR_RESP}) |->
      (chunk_n != 0 && chunk_n <= chunk_max &&
       ({1'b0, src_q[11:0]} + 13'(chunk_n) <= 13'(PAGE_BYTES)) &&
       ({1'b0, dst_q[11:0]} + 13'(chunk_n) <= 13'(PAGE_BYTES)) &&
       32'(chunk_n) <= rem_q));

  // Read data only arrives while this channel is waiting for it.
  a_rd_expected: assert property (@(posedge clk) disable iff (!rst_n)
    rd_valid |-> (state_q inside {S_FETCH_DATA, S_RD_DATA}));
  a_wr_expected: assert property (@(posedge clk) disable iff (!rst_n)
    wr_resp_valid |-> (state_q == S_WR_RESP));

  // The descriptor fetch is exactly FETCH_BEATS beats; a data burst is exactly chunk_len+1.
  a_fetch_beats: assert property (@(posedge clk) disable iff (!rst_n)
    (state_q == S_FETCH_DATA && rd_valid) |-> (rd_last == (beat_q == 4'(FETCH_BEATS - 1))));
  a_read_beats: assert property (@(posedge clk) disable iff (!rst_n)
    (state_q == S_RD_DATA && rd_valid) |-> (rd_last == (beat_q == chunk_len)));

  // The chain limit is never exceeded.
  a_chain_limit: assert property (@(posedge clk) disable iff (!rst_n)
    count_q <= 9'(MAX_CHAIN));
`endif

endmodule
