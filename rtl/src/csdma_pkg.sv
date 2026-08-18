// SPDX-License-Identifier: MIT
//
// csdma_pkg: constants and types shared by the ChipSim DMA RTL.
//
// Every value here is taken from docs/REGISTERS.md (spec v1.0). Section numbers in comments
// refer to that document. Register offsets match include/chipsim_dma_regs.h.

package csdma_pkg;

  // ---------------------------------------------------------------------------------------
  // Block geometry (section 1, CAPS register)
  // ---------------------------------------------------------------------------------------
  localparam int unsigned NUM_CH         = 4;
  localparam int unsigned CH_W           = $clog2(NUM_CH);
  localparam int unsigned ADDR_BITS      = 40;   // bus-master address width
  localparam int unsigned DATA_W         = 64;   // bus-master data width (8 bytes per beat)
  localparam int unsigned STRB_W         = DATA_W / 8;
  localparam int unsigned REG_AW         = 12;   // 4 KiB register window
  localparam int unsigned MAX_BURST_LOG2 = 4;    // 16 beats
  localparam int unsigned MAX_BEATS      = 1 << MAX_BURST_LOG2;
  localparam int unsigned PAGE_BYTES     = 4096; // chunks never cross this (section 4.1)
  localparam int unsigned MAX_CHAIN      = 256;  // CHAIN_LEN limit (section 4.2)

  // Timing constants that are part of the block (section 5). LAT_RD / LAT_WR are properties
  // of the memory system, not of this block, so they do not appear here.
  localparam int unsigned FETCH_BEATS    = 4;    // 32-byte descriptor = 4 beats
  localparam int unsigned T_DEC          = 2;    // descriptor decode cycles

  // ---------------------------------------------------------------------------------------
  // Register map (section 2)
  // ---------------------------------------------------------------------------------------
  localparam logic [REG_AW-1:0] REG_ID             = 12'h000;
  localparam logic [REG_AW-1:0] REG_VERSION        = 12'h004;
  localparam logic [REG_AW-1:0] REG_CAPS           = 12'h008;
  localparam logic [REG_AW-1:0] REG_SOFT_RESET     = 12'h00C;
  localparam logic [REG_AW-1:0] REG_IRQ_STATUS     = 12'h010;
  localparam logic [REG_AW-1:0] REG_IRQ_MASK       = 12'h014;
  localparam logic [REG_AW-1:0] REG_PERF_CYCLES_LO = 12'h020;
  localparam logic [REG_AW-1:0] REG_PERF_CYCLES_HI = 12'h024;
  localparam logic [REG_AW-1:0] REG_PERF_BYTES_LO  = 12'h028;
  localparam logic [REG_AW-1:0] REG_PERF_BYTES_HI  = 12'h02C;

  localparam logic [31:0] ID_VALUE      = 32'h4353_4D44; // "CSMD"
  localparam logic [31:0] VERSION_VALUE = 32'h0001_0000; // 1.0
  localparam logic [31:0] CAPS_VALUE    = {8'(STRB_W), 8'(ADDR_BITS), 8'(MAX_BEATS), 4'h0,
                                           4'(NUM_CH)};  // 0x08281004

  // IRQ_STATUS / IRQ_MASK: DONE[3:0], DESC[11:8], ERR[19:16]
  localparam int unsigned IRQ_DONE_LSB = 0;
  localparam int unsigned IRQ_DESC_LSB = 8;
  localparam int unsigned IRQ_ERR_LSB  = 16;
  localparam logic [31:0] IRQ_VALID    = 32'h000F_0F0F;

  // Channel n lives at CH_BASE + n * CH_STRIDE; registers are decoded on offset bits [5:0].
  localparam logic [3:0] CH_REGION      = 4'h1;  // offset[11:8] == 1 selects 0x100..0x1FF
  localparam logic [5:0] CH_CTRL        = 6'h00;
  localparam logic [5:0] CH_STATUS      = 6'h04;
  localparam logic [5:0] CH_DESC_LO     = 6'h08;
  localparam logic [5:0] CH_DESC_HI     = 6'h0C;
  localparam logic [5:0] CH_CUR_DESC_LO = 6'h10;
  localparam logic [5:0] CH_CUR_DESC_HI = 6'h14;
  localparam logic [5:0] CH_BYTES_DONE  = 6'h18;
  localparam logic [5:0] CH_DESC_COUNT  = 6'h1C;

  // CH_CTRL bit positions
  localparam int unsigned CTRL_ENABLE       = 0;
  localparam int unsigned CTRL_START        = 1;
  localparam int unsigned CTRL_ABORT        = 2;
  localparam int unsigned CTRL_DESC_IRQ_ALL = 4;
  localparam int unsigned CTRL_BURST_LSB    = 8;

  // Descriptor flags (section 3)
  localparam int unsigned DESC_F_LAST = 0;
  localparam int unsigned DESC_F_IRQ  = 1;

  // CH_STATUS.ERR_CODE (section 2.2)
  typedef enum logic [3:0] {
    ERR_NONE        = 4'd0,
    ERR_DESC_BUSERR = 4'd1,
    ERR_SRC_BUSERR  = 4'd2,
    ERR_DST_BUSERR  = 4'd3,
    ERR_DESC_ALIGN  = 4'd4,
    ERR_ZERO_LEN    = 4'd5,
    ERR_CHAIN_LEN   = 4'd6,
    ERR_ABORTED     = 4'd7,
    ERR_ADDR_ALIGN  = 4'd8
  } err_code_e;

  // AXI response codes
  localparam logic [1:0] AXI_RESP_OKAY   = 2'b00;
  localparam logic [1:0] AXI_RESP_SLVERR = 2'b10;
  localparam logic [1:0] AXI_RESP_DECERR = 2'b11;
  localparam logic [2:0] AXI_SIZE_8B     = 3'd3;
  localparam logic [1:0] AXI_BURST_INCR  = 2'b01;

  // ---------------------------------------------------------------------------------------
  // Internal interfaces
  // ---------------------------------------------------------------------------------------

  // One burst request from a channel to the shared bus master. `addr_hi_nz` flags a 64-bit
  // address with bits above ADDR_BITS set: it cannot be put on the 40-bit bus, so it travels
  // as the AxUSER sideband and the interconnect answers it with DECERR (section 3).
  typedef struct packed {
    logic                       write;
    logic [ADDR_BITS-1:0]       addr;
    logic                       addr_hi_nz;
    logic [MAX_BURST_LOG2-1:0]  len;        // beats - 1 (AXI encoding)
    logic [STRB_W-1:0]          last_strb;  // byte strobe of the final write beat
  } bus_req_t;

  // Software-visible channel state, read through the register window.
  typedef struct packed {
    logic        busy;
    logic        done;
    logic        error;
    err_code_e   err_code;
    logic [63:0] cur_desc;
    logic [31:0] bytes_done;
    logic [8:0]  desc_count;   // 0..256
  } ch_status_t;

endpackage
