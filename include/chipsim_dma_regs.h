/* SPDX-License-Identifier: MIT */
/*
 * ChipSim DMA engine register definitions, spec version 1.0.
 *
 * GENERATED from spec/chipsim_dma.yaml by tools/regmap. Do not edit by hand.
 * See docs/REGISTERS.md for the behaviour behind every field.
 */
#ifndef CHIPSIM_DMA_REGS_H
#define CHIPSIM_DMA_REGS_H

#define CSDMA_REG_SIZE              0x1000u
#define CSDMA_NUM_CH                4u
#define CSDMA_MAX_CHAIN             256u
#define CSDMA_DESC_SIZE             32u
#define CSDMA_DESC_ALIGN            32u
#define CSDMA_ADDR_ALIGN            8u
#define CSDMA_ADDR_BITS             40u
#define CSDMA_BUS_BYTES             8u
#define CSDMA_MAX_BURST_LOG2        4u
#define CSDMA_PAGE_SIZE             4096u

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

#define CSDMA_ID_VALUE              0x43534D44u /* "CSMD" */
#define CSDMA_VERSION_VALUE         0x00010000u
#define CSDMA_CAPS_VALUE            0x08281004u

#define CSDMA_CAPS_NUM_CH_SHIFT     0
#define CSDMA_CAPS_NUM_CH_MASK      0x0000000Fu
#define CSDMA_CAPS_MAX_BURST_SHIFT  8
#define CSDMA_CAPS_MAX_BURST_MASK   0x0000FF00u
#define CSDMA_CAPS_ADDR_BITS_SHIFT  16
#define CSDMA_CAPS_ADDR_BITS_MASK   0x00FF0000u
#define CSDMA_CAPS_BUS_BYTES_SHIFT  24
#define CSDMA_CAPS_BUS_BYTES_MASK   0xFF000000u

#define CSDMA_SOFT_RESET_RST        (1u << 0)

/* IRQ_STATUS / IRQ_MASK: one bit per channel in each group */
#define CSDMA_IRQ_DONE(ch)          (1u << (ch))
#define CSDMA_IRQ_DESC(ch)          (1u << (8 + (ch)))
#define CSDMA_IRQ_ERR(ch)           (1u << (16 + (ch)))
#define CSDMA_IRQ_CH_ALL(ch)        (CSDMA_IRQ_DONE(ch) | CSDMA_IRQ_DESC(ch) | CSDMA_IRQ_ERR(ch))
#define CSDMA_IRQ_VALID_MASK        0x000F0F0Fu

/* Channel registers: channel n at CSDMA_CH_BASE(n) */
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

#define CSDMA_CH_CTRL_ENABLE        (1u << 0)
#define CSDMA_CH_CTRL_START         (1u << 1)
#define CSDMA_CH_CTRL_ABORT         (1u << 2)
#define CSDMA_CH_CTRL_DESC_IRQ_ALL  (1u << 4)
#define CSDMA_CH_CTRL_BURST_SHIFT   8
#define CSDMA_CH_CTRL_BURST_MASK    0x00000700u
#define CSDMA_CH_CTRL_RW_MASK       0x00000711u /* bits that read back */

#define CSDMA_CH_STATUS_BUSY        (1u << 0)
#define CSDMA_CH_STATUS_DONE        (1u << 1)
#define CSDMA_CH_STATUS_ERROR       (1u << 2)
#define CSDMA_CH_STATUS_ERR_SHIFT   8
#define CSDMA_CH_STATUS_ERR_MASK    0x00000F00u

#define CSDMA_CH_DESC_HI_MASK       0x000000FFu /* ADDR_BITS = 40 */

/* CH_STATUS.ERR_CODE */
#define CSDMA_ERR_NONE              0u
#define CSDMA_ERR_DESC_BUSERR       1u
#define CSDMA_ERR_SRC_BUSERR        2u
#define CSDMA_ERR_DST_BUSERR        3u
#define CSDMA_ERR_DESC_ALIGN        4u
#define CSDMA_ERR_ZERO_LEN          5u
#define CSDMA_ERR_CHAIN_LEN         6u
#define CSDMA_ERR_ABORTED           7u
#define CSDMA_ERR_ADDR_ALIGN        8u

/* Descriptor layout (little-endian, 32 bytes) */
#define CSDMA_DESC_SRC              0x00u
#define CSDMA_DESC_DST              0x08u
#define CSDMA_DESC_LEN              0x10u
#define CSDMA_DESC_FLAGS            0x14u
#define CSDMA_DESC_NEXT             0x18u
#define CSDMA_DESC_F_LAST           (1u << 0)
#define CSDMA_DESC_F_IRQ            (1u << 1)

/* Timing parameters (docs/REGISTERS.md section 5), in bus clock cycles */
#define CSDMA_CLK_PERIOD_NS         10u
#define CSDMA_LAT_RD_DEFAULT        2u
#define CSDMA_LAT_WR_DEFAULT        2u
#define CSDMA_T_DEC                 2u
#define CSDMA_FETCH_BEATS           4u

/* Platform integration (QEMU virt) */
#define CSDMA_VIRT_BASE             0x0B000000u
#define CSDMA_VIRT_SPI_BASE         12u         /* SPIs 12..15, channel n = base + n */
#define CSDMA_COMPATIBLE            "chipsim,dma-1.0"

/* Vector platform (cross-check) */
#define CSDMA_VEC_RAM_BASE          0x40000000u
#define CSDMA_VEC_RAM_SIZE          0x08000000u
#define CSDMA_VEC_FAULT_BASE        0x80000000u
#define CSDMA_VEC_FAULT_SIZE        0x10000000u

#endif /* CHIPSIM_DMA_REGS_H */
