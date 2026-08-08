// SPDX-License-Identifier: MIT
// ChipSim DMA engine register definitions, spec version 1.0.
// GENERATED from spec/chipsim_dma.yaml by tools/regmap. Do not edit by hand.
// Regenerate: python -m tools.regmap gen-all
// Names match the C header without the CSDMA_ prefix; per-channel helpers are
// lower-case functions. Single-bit fields also get a <NAME>_BIT index.
package chipsim_dma_pkg;
  localparam logic [31:0] REG_SIZE = 32'h00001000;  // Size of the register window in bytes
  localparam int unsigned NUM_CH = 4;  // Number of channels
  localparam int unsigned MAX_CHAIN = 256;  // Maximum descriptors in one chain (more is CHAIN_LEN)
  localparam int unsigned DESC_SIZE = 32;  // Descriptor size in bytes
  localparam int unsigned DESC_ALIGN = 32;  // Required descriptor address alignment in bytes
  localparam int unsigned ADDR_ALIGN = 8;  // Required src and dst alignment in bytes
  localparam int unsigned ADDR_BITS = 40;  // Physical address width of the bus master
  localparam int unsigned BUS_BYTES = 8;  // Bus master data width in bytes (one beat)
  localparam int unsigned MAX_BURST_LOG2 = 4;  // Largest meaningful CH_CTRL.BURST value (16 beats)
  localparam int unsigned PAGE_SIZE = 4096;  // A chunk never crosses this boundary on either side

  // Global registers
  localparam logic [31:0] ID = 32'h00000000;
  localparam logic [31:0] VERSION = 32'h00000004;
  localparam logic [31:0] CAPS = 32'h00000008;
  localparam logic [31:0] SOFT_RESET = 32'h0000000C;
  localparam logic [31:0] IRQ_STATUS = 32'h00000010;
  localparam logic [31:0] IRQ_MASK = 32'h00000014;
  localparam logic [31:0] PERF_CYCLES_LO = 32'h00000020;
  localparam logic [31:0] PERF_CYCLES_HI = 32'h00000024;
  localparam logic [31:0] PERF_BYTES_LO = 32'h00000028;
  localparam logic [31:0] PERF_BYTES_HI = 32'h0000002C;
  localparam logic [31:0] ID_VALUE = 32'h43534D44;  // ASCII "CSMD"
  localparam logic [31:0] VERSION_VALUE = 32'h00010000;  // Spec version, major.minor
  localparam logic [31:0] CAPS_VALUE = 32'h08281004;  // Capabilities

  // VERSION fields
  localparam int unsigned VERSION_MAJOR_SHIFT = 16;
  localparam logic [31:0] VERSION_MAJOR_MASK = 32'hFFFF0000;
  localparam int unsigned VERSION_MINOR_SHIFT = 0;
  localparam logic [31:0] VERSION_MINOR_MASK = 32'h0000FFFF;

  // CAPS fields
  localparam int unsigned CAPS_NUM_CH_SHIFT = 0;
  localparam logic [31:0] CAPS_NUM_CH_MASK = 32'h0000000F;
  localparam int unsigned CAPS_MAX_BURST_SHIFT = 8;
  localparam logic [31:0] CAPS_MAX_BURST_MASK = 32'h0000FF00;
  localparam int unsigned CAPS_ADDR_BITS_SHIFT = 16;
  localparam logic [31:0] CAPS_ADDR_BITS_MASK = 32'h00FF0000;
  localparam int unsigned CAPS_BUS_BYTES_SHIFT = 24;
  localparam logic [31:0] CAPS_BUS_BYTES_MASK = 32'hFF000000;
  localparam logic [31:0] CAPS_VALID_MASK = 32'hFFFFFF0F;  // implemented bits

  // SOFT_RESET fields
  localparam int unsigned SOFT_RESET_RST_BIT = 0;
  localparam logic [31:0] SOFT_RESET_RST = 32'h00000001;
  localparam logic [31:0] SOFT_RESET_VALID_MASK = 32'h00000001;  // implemented bits

  // IRQ_STATUS fields
  function automatic logic [31:0] irq_done(input int unsigned ch);
    return 32'h1 << (0 + ch);
  endfunction
  localparam int unsigned IRQ_DONE_SHIFT = 0;
  localparam logic [31:0] IRQ_DONE_MASK = 32'h0000000F;
  function automatic logic [31:0] irq_desc(input int unsigned ch);
    return 32'h1 << (8 + ch);
  endfunction
  localparam int unsigned IRQ_DESC_SHIFT = 8;
  localparam logic [31:0] IRQ_DESC_MASK = 32'h00000F00;
  function automatic logic [31:0] irq_err(input int unsigned ch);
    return 32'h1 << (16 + ch);
  endfunction
  localparam int unsigned IRQ_ERR_SHIFT = 16;
  localparam logic [31:0] IRQ_ERR_MASK = 32'h000F0000;
  function automatic logic [31:0] irq_ch_all(input int unsigned ch);
    return irq_done(ch) | irq_desc(ch) | irq_err(ch);
  endfunction
  localparam logic [31:0] IRQ_VALID_MASK = 32'h000F0F0F;  // implemented bits

  // Channel registers: channel n at CH_BASE(n)
  function automatic logic [31:0] ch_base(input int unsigned n);
    return 32'h100 + n * 32'h40;
  endfunction
  localparam logic [31:0] CH_STRIDE = 32'h00000040;
  localparam logic [31:0] CH_CTRL = 32'h00000000;
  localparam logic [31:0] CH_STATUS = 32'h00000004;
  localparam logic [31:0] CH_DESC_LO = 32'h00000008;
  localparam logic [31:0] CH_DESC_HI = 32'h0000000C;
  localparam logic [31:0] CH_CUR_DESC_LO = 32'h00000010;
  localparam logic [31:0] CH_CUR_DESC_HI = 32'h00000014;
  localparam logic [31:0] CH_BYTES_DONE = 32'h00000018;
  localparam logic [31:0] CH_DESC_COUNT = 32'h0000001C;
  function automatic logic [31:0] ch_reg(input int unsigned n, input logic [31:0] r);
    return ch_base(n) + r;
  endfunction

  // CH_CTRL fields
  localparam int unsigned CH_CTRL_ENABLE_BIT = 0;
  localparam logic [31:0] CH_CTRL_ENABLE = 32'h00000001;
  localparam int unsigned CH_CTRL_START_BIT = 1;
  localparam logic [31:0] CH_CTRL_START = 32'h00000002;
  localparam int unsigned CH_CTRL_ABORT_BIT = 2;
  localparam logic [31:0] CH_CTRL_ABORT = 32'h00000004;
  localparam int unsigned CH_CTRL_DESC_IRQ_ALL_BIT = 4;
  localparam logic [31:0] CH_CTRL_DESC_IRQ_ALL = 32'h00000010;
  localparam int unsigned CH_CTRL_BURST_SHIFT = 8;
  localparam logic [31:0] CH_CTRL_BURST_MASK = 32'h00000700;
  localparam logic [31:0] CH_CTRL_VALID_MASK = 32'h00000717;  // implemented bits
  localparam logic [31:0] CH_CTRL_RW_MASK = 32'h00000711;  // bits that read back

  // CH_STATUS fields
  localparam int unsigned CH_STATUS_BUSY_BIT = 0;
  localparam logic [31:0] CH_STATUS_BUSY = 32'h00000001;
  localparam int unsigned CH_STATUS_DONE_BIT = 1;
  localparam logic [31:0] CH_STATUS_DONE = 32'h00000002;
  localparam int unsigned CH_STATUS_ERROR_BIT = 2;
  localparam logic [31:0] CH_STATUS_ERROR = 32'h00000004;
  localparam int unsigned CH_STATUS_ERR_SHIFT = 8;
  localparam logic [31:0] CH_STATUS_ERR_MASK = 32'h00000F00;
  localparam logic [31:0] CH_STATUS_VALID_MASK = 32'h00000F07;  // implemented bits

  // CH_DESC_HI fields
  localparam int unsigned CH_DESC_HI_SHIFT = 0;
  localparam logic [31:0] CH_DESC_HI_MASK = 32'h000000FF;
  localparam logic [31:0] CH_DESC_HI_VALID_MASK = 32'h000000FF;  // implemented bits

  // CH_STATUS.ERR_CODE values
  localparam int unsigned ERR_NONE = 0;  // no error
  localparam int unsigned ERR_DESC_BUSERR = 1;  // bus error while fetching a descriptor
  localparam int unsigned ERR_SRC_BUSERR = 2;  // bus error while reading source data
  localparam int unsigned ERR_DST_BUSERR = 3;  // bus error while writing destination data
  localparam int unsigned ERR_DESC_ALIGN = 4;  // descriptor address not 32-byte aligned
  localparam int unsigned ERR_ZERO_LEN = 5;  // descriptor len is 0
  localparam int unsigned ERR_CHAIN_LEN = 6;  // chain longer than 256 descriptors
  localparam int unsigned ERR_ABORTED = 7;  // software wrote ABORT
  localparam int unsigned ERR_ADDR_ALIGN = 8;  // descriptor src or dst not 8-byte aligned

  // Descriptor layout (little-endian, 32 bytes)
  localparam logic [31:0] DESC_SRC = 32'h00000000;
  localparam logic [31:0] DESC_DST = 32'h00000008;
  localparam logic [31:0] DESC_LEN = 32'h00000010;
  localparam logic [31:0] DESC_FLAGS = 32'h00000014;
  localparam logic [31:0] DESC_NEXT = 32'h00000018;
  localparam int unsigned DESC_F_LAST_BIT = 0;
  localparam logic [31:0] DESC_F_LAST = 32'h00000001;
  localparam int unsigned DESC_F_IRQ_BIT = 1;
  localparam logic [31:0] DESC_F_IRQ = 32'h00000002;

  // Timing parameters (docs/REGISTERS.md section 5), in bus clock cycles
  localparam int unsigned CLK_PERIOD_NS = 10;  // Bus clock period (100 MHz)
  localparam int unsigned LAT_RD_DEFAULT = 2;  // Cycles from a read burst's request to its first beat
  localparam int unsigned LAT_WR_DEFAULT = 2;  // Cycles of write-burst overhead (address and response)
  localparam int unsigned T_DEC = 2;  // Cycles to decode a fetched descriptor
  localparam int unsigned FETCH_BEATS = 4;  // Beats in a descriptor fetch

  // Platform integration (QEMU virt)
  localparam logic [31:0] VIRT_BASE = 32'h0B000000;  // Register window base address
  localparam logic [31:0] VIRT_SIZE = 32'h00001000;  // Register window size
  localparam int unsigned VIRT_SPI_BASE = 12;  // SPIs 12..15, channel n = base + n, level-high
  localparam string COMPATIBLE = "chipsim,dma-1.0";  // Device-tree compatible
  localparam int unsigned VIRT_DMA_CELLS = 1;  // #dma-cells (channel number)

  // Vector platform (cross-check)
  localparam logic [31:0] VEC_RAM_BASE = 32'h40000000;  // Vector-platform RAM base
  localparam logic [31:0] VEC_RAM_SIZE = 32'h08000000;  // Vector-platform RAM size (128 MiB)
  localparam logic [31:0] VEC_FAULT_BASE = 32'h80000000;  // Window guaranteed to bus-error
  localparam logic [31:0] VEC_FAULT_SIZE = 32'h10000000;  // Size of the faulting window

  typedef enum logic [3:0] {
    ERR_NONE_E = 4'd0,
    ERR_DESC_BUSERR_E = 4'd1,
    ERR_SRC_BUSERR_E = 4'd2,
    ERR_DST_BUSERR_E = 4'd3,
    ERR_DESC_ALIGN_E = 4'd4,
    ERR_ZERO_LEN_E = 4'd5,
    ERR_CHAIN_LEN_E = 4'd6,
    ERR_ABORTED_E = 4'd7,
    ERR_ADDR_ALIGN_E = 4'd8
  } err_code_e;

  // Register reset values
  localparam logic [31:0] ID_RESET = 32'h43534D44;
  localparam logic [31:0] VERSION_RESET = 32'h00010000;
  localparam logic [31:0] CAPS_RESET = 32'h08281004;
  localparam logic [31:0] SOFT_RESET_RESET = 32'h00000000;
  localparam logic [31:0] IRQ_STATUS_RESET = 32'h00000000;
  localparam logic [31:0] IRQ_MASK_RESET = 32'h00000000;
  localparam logic [31:0] PERF_CYCLES_LO_RESET = 32'h00000000;
  localparam logic [31:0] PERF_CYCLES_HI_RESET = 32'h00000000;
  localparam logic [31:0] PERF_BYTES_LO_RESET = 32'h00000000;
  localparam logic [31:0] PERF_BYTES_HI_RESET = 32'h00000000;
  localparam logic [31:0] CH_CTRL_RESET = 32'h00000000;
  localparam logic [31:0] CH_STATUS_RESET = 32'h00000000;
  localparam logic [31:0] CH_DESC_LO_RESET = 32'h00000000;
  localparam logic [31:0] CH_DESC_HI_RESET = 32'h00000000;
  localparam logic [31:0] CH_CUR_DESC_LO_RESET = 32'h00000000;
  localparam logic [31:0] CH_CUR_DESC_HI_RESET = 32'h00000000;
  localparam logic [31:0] CH_BYTES_DONE_RESET = 32'h00000000;
  localparam logic [31:0] CH_DESC_COUNT_RESET = 32'h00000000;
endpackage : chipsim_dma_pkg
