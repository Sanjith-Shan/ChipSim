// SPDX-License-Identifier: MIT
//
// csdma_arbiter: round-robin arbiter for the shared bus master (spec 5.2).
//
// The grant is combinational from the request vector and the priority pointer, so a request
// that appears in a cycle where the bus is free is granted in that same cycle. The pointer
// moves only when the bus master accepts the granted request: the channel after the winner
// becomes the highest priority. It starts at channel 0 after hardware or soft reset.

module csdma_arbiter #(
  parameter int unsigned N = 4
) (
  input  logic                 clk,
  input  logic                 rst_n,
  input  logic                 soft_rst,
  input  logic [N-1:0]         req,
  input  logic                 accept,     // the granted request was taken this cycle
  output logic                 gnt_valid,
  output logic [$clog2(N)-1:0] gnt_idx
);

  localparam int unsigned IW = $clog2(N);

  logic [IW-1:0] ptr_q;

  always_comb begin
    gnt_valid = 1'b0;
    gnt_idx   = ptr_q;
    // Scan N positions starting at the pointer; the first requester wins. The loop is written
    // from the far end so that the nearest requester is the last (winning) assignment.
    for (int i = N - 1; i >= 0; i--) begin
      if (req[IW'((32'(ptr_q) + 32'(i)) % N)]) begin
        gnt_valid = 1'b1;
        gnt_idx   = IW'((32'(ptr_q) + 32'(i)) % N);
      end
    end
  end

  always_ff @(posedge clk) begin
    if (!rst_n)                   ptr_q <= '0;
    else if (soft_rst)            ptr_q <= '0;
    else if (accept && gnt_valid) ptr_q <= IW'((32'(gnt_idx) + 1) % N);
  end

`ifndef SYNTHESIS
  // The grant always points at a requester.
  a_gnt_is_req: assert property (@(posedge clk) disable iff (!rst_n)
    gnt_valid |-> req[gnt_idx]);
  // Nothing is granted when nobody asks.
  a_no_req_no_gnt: assert property (@(posedge clk) disable iff (!rst_n)
    (req == '0) |-> !gnt_valid);
`endif

endmodule
