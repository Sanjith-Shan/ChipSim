/* SPDX-License-Identifier: MIT */
/*
 * ChipSim DMA engine register definitions, spec version 1.0.
 *
 * GENERATED from spec/chipsim_dma.yaml by tools/regmap. Do not edit by hand.
 * Regenerate: python -m tools.regmap gen-all
 * See docs/REGISTERS.md for the behaviour behind every field.
 */
#ifndef CHIPSIM_DMA_REGS_H
#define CHIPSIM_DMA_REGS_H

#define CSDMA_REG_SIZE              0x1000u /* Size of the register window in bytes */
#define CSDMA_NUM_CH                4u /* Number of channels */
#define CSDMA_MAX_CHAIN             256u /* Maximum descriptors in one chain (more is CHAIN_LEN) */
#define CSDMA_DESC_SIZE             32u /* Descriptor size in bytes */
#define CSDMA_DESC_ALIGN            32u /* Required descriptor address alignment in bytes */
#define CSDMA_ADDR_ALIGN            8u /* Required src and dst alignment in bytes */
#define CSDMA_ADDR_BITS             40u /* Physical address width of the bus master */
#define CSDMA_BUS_BYTES             8u /* Bus master data width in bytes (one beat) */
#define CSDMA_MAX_BURST_LOG2        4u /* Largest meaningful CH_CTRL.BURST value (16 beats) */
#define CSDMA_PAGE_SIZE             4096u /* A chunk never crosses this boundary on either side */

/* Global registers */
#define CSDMA_ID                    0x000u
#define CSDMA_VERSION               0x004u
#define CSDMA_CAPS                  0x008u
#define CSDMA_SOFT_RESET            0x00Cu
#define CSDMA_IRQ_STATUS            0x010u
#define CSDMA_IRQ_MASK              0x014u
#define CSDMA_PERF_CYCLES_LO        0x020u
#define CSDMA_PERF_CYCLES_HI        0x024u
#define CSDMA_PERF_BYTES_LO         0x028u
#define CSDMA_PERF_BYTES_HI         0x02Cu
#define CSDMA_ID_VALUE              0x43534D44u /* ASCII "CSMD" */
#define CSDMA_VERSION_VALUE         0x00010000u /* Spec version, major.minor */
#define CSDMA_CAPS_VALUE            0x08281004u /* Capabilities */

/* VERSION fields */
#define CSDMA_VERSION_MAJOR_SHIFT   16
#define CSDMA_VERSION_MAJOR_MASK    0xFFFF0000u
#define CSDMA_VERSION_MINOR_SHIFT   0
#define CSDMA_VERSION_MINOR_MASK    0x0000FFFFu

/* CAPS fields */
#define CSDMA_CAPS_NUM_CH_SHIFT     0
#define CSDMA_CAPS_NUM_CH_MASK      0x0000000Fu
#define CSDMA_CAPS_MAX_BURST_SHIFT  8
#define CSDMA_CAPS_MAX_BURST_MASK   0x0000FF00u
#define CSDMA_CAPS_ADDR_BITS_SHIFT  16
#define CSDMA_CAPS_ADDR_BITS_MASK   0x00FF0000u
#define CSDMA_CAPS_BUS_BYTES_SHIFT  24
#define CSDMA_CAPS_BUS_BYTES_MASK   0xFF000000u
#define CSDMA_CAPS_VALID_MASK       0xFFFFFF0Fu /* implemented bits */

/* SOFT_RESET fields */
#define CSDMA_SOFT_RESET_RST        (1u << 0)
#define CSDMA_SOFT_RESET_VALID_MASK 0x00000001u /* implemented bits */

/* IRQ_STATUS fields */
#define CSDMA_IRQ_DONE(ch)          (1u << (ch))
#define CSDMA_IRQ_DONE_SHIFT        0
#define CSDMA_IRQ_DONE_MASK         0x0000000Fu
#define CSDMA_IRQ_DESC(ch)          (1u << (8 + (ch)))
#define CSDMA_IRQ_DESC_SHIFT        8
#define CSDMA_IRQ_DESC_MASK         0x00000F00u
#define CSDMA_IRQ_ERR(ch)           (1u << (16 + (ch)))
#define CSDMA_IRQ_ERR_SHIFT         16
#define CSDMA_IRQ_ERR_MASK          0x000F0000u
#define CSDMA_IRQ_CH_ALL(ch)        (CSDMA_IRQ_DONE(ch) | CSDMA_IRQ_DESC(ch) | CSDMA_IRQ_ERR(ch))
#define CSDMA_IRQ_VALID_MASK        0x000F0F0Fu /* implemented bits */

/* Channel registers: channel n at CH_BASE(n) */
#define CSDMA_CH_BASE(n)            (0x100u + (n) * 0x40u)
#define CSDMA_CH_STRIDE             0x40u
#define CSDMA_CH_CTRL               0x00u
#define CSDMA_CH_STATUS             0x04u
#define CSDMA_CH_DESC_LO            0x08u
#define CSDMA_CH_DESC_HI            0x0Cu
#define CSDMA_CH_CUR_DESC_LO        0x10u
#define CSDMA_CH_CUR_DESC_HI        0x14u
#define CSDMA_CH_BYTES_DONE         0x18u
#define CSDMA_CH_DESC_COUNT         0x1Cu
#define CSDMA_CH_REG(n, r)          (CSDMA_CH_BASE(n) + (r))

/* CH_CTRL fields */
#define CSDMA_CH_CTRL_ENABLE        (1u << 0)
#define CSDMA_CH_CTRL_START         (1u << 1)
#define CSDMA_CH_CTRL_ABORT         (1u << 2)
#define CSDMA_CH_CTRL_DESC_IRQ_ALL  (1u << 4)
#define CSDMA_CH_CTRL_BURST_SHIFT   8
#define CSDMA_CH_CTRL_BURST_MASK    0x00000700u
#define CSDMA_CH_CTRL_VALID_MASK    0x00000717u /* implemented bits */
#define CSDMA_CH_CTRL_RW_MASK       0x00000711u /* bits that read back */

/* CH_STATUS fields */
#define CSDMA_CH_STATUS_BUSY        (1u << 0)
#define CSDMA_CH_STATUS_DONE        (1u << 1)
#define CSDMA_CH_STATUS_ERROR       (1u << 2)
#define CSDMA_CH_STATUS_ERR_SHIFT   8
#define CSDMA_CH_STATUS_ERR_MASK    0x00000F00u
#define CSDMA_CH_STATUS_VALID_MASK  0x00000F07u /* implemented bits */

/* CH_DESC_HI fields */
#define CSDMA_CH_DESC_HI_SHIFT      0
#define CSDMA_CH_DESC_HI_MASK       0x000000FFu
#define CSDMA_CH_DESC_HI_VALID_MASK 0x000000FFu /* implemented bits */

/* CH_STATUS.ERR_CODE values */
#define CSDMA_ERR_NONE              0u /* no error */
#define CSDMA_ERR_DESC_BUSERR       1u /* bus error while fetching a descriptor */
#define CSDMA_ERR_SRC_BUSERR        2u /* bus error while reading source data */
#define CSDMA_ERR_DST_BUSERR        3u /* bus error while writing destination data */
#define CSDMA_ERR_DESC_ALIGN        4u /* descriptor address not 32-byte aligned */
#define CSDMA_ERR_ZERO_LEN          5u /* descriptor len is 0 */
#define CSDMA_ERR_CHAIN_LEN         6u /* chain longer than 256 descriptors */
#define CSDMA_ERR_ABORTED           7u /* software wrote ABORT */
#define CSDMA_ERR_ADDR_ALIGN        8u /* descriptor src or dst not 8-byte aligned */

/* Descriptor layout (little-endian, 32 bytes) */
#define CSDMA_DESC_SRC              0x00u
#define CSDMA_DESC_DST              0x08u
#define CSDMA_DESC_LEN              0x10u
#define CSDMA_DESC_FLAGS            0x14u
#define CSDMA_DESC_NEXT             0x18u
#define CSDMA_DESC_F_LAST           (1u << 0)
#define CSDMA_DESC_F_IRQ            (1u << 1)

/* Timing parameters (docs/REGISTERS.md section 5), in bus clock cycles */
#define CSDMA_CLK_PERIOD_NS         10u /* Bus clock period (100 MHz) */
#define CSDMA_LAT_RD_DEFAULT        2u /* Cycles from a read burst's request to its first beat */
#define CSDMA_LAT_WR_DEFAULT        2u /* Cycles of write-burst overhead (address and response) */
#define CSDMA_T_DEC                 2u /* Cycles to decode a fetched descriptor */
#define CSDMA_FETCH_BEATS           4u /* Beats in a descriptor fetch */

/* Platform integration (QEMU virt) */
#define CSDMA_VIRT_BASE             0x0B000000u /* Register window base address */
#define CSDMA_VIRT_SIZE             0x1000u /* Register window size */
#define CSDMA_VIRT_SPI_BASE         12u /* SPIs 12..15, channel n = base + n, level-high */
#define CSDMA_COMPATIBLE            "chipsim,dma-1.0" /* Device-tree compatible */
#define CSDMA_VIRT_DMA_CELLS        1u /* #dma-cells (channel number) */

/* Vector platform (cross-check) */
#define CSDMA_VEC_RAM_BASE          0x40000000u /* Vector-platform RAM base */
#define CSDMA_VEC_RAM_SIZE          0x08000000u /* Vector-platform RAM size (128 MiB) */
#define CSDMA_VEC_FAULT_BASE        0x80000000u /* Window guaranteed to bus-error */
#define CSDMA_VEC_FAULT_SIZE        0x10000000u /* Size of the faulting window */

#endif /* CHIPSIM_DMA_REGS_H */
