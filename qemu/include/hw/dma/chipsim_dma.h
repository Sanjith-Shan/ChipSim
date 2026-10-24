/*
 * ChipSim DMA engine: 4-channel descriptor-based memory-to-memory DMA.
 *
 * Functional model of the block specified in ChipSim docs/REGISTERS.md
 * (spec version 1.0), with the spec's reference timing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_CHIPSIM_DMA_H
#define HW_DMA_CHIPSIM_DMA_H

#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "hw/dma/chipsim_dma_regs.h"

#define TYPE_CHIPSIM_DMA "chipsim-dma"
OBJECT_DECLARE_SIMPLE_TYPE(ChipsimDmaState, CHIPSIM_DMA)

/* Largest chunk: MAX_BURST beats of BUS_BYTES each (spec 4.1). */
#define CHIPSIM_DMA_MAX_CHUNK \
    (CSDMA_BUS_BYTES << CSDMA_MAX_BURST_LOG2)

/*
 * Where a busy channel is in its chain walk (spec 4.2). Every phase ends at
 * ChipsimDmaChannel::t_end; the action of that phase happens at that instant.
 */
typedef enum ChipsimDmaPhase {
    CHIPSIM_DMA_IDLE,
    CHIPSIM_DMA_FETCH,   /* descriptor read burst in progress */
    CHIPSIM_DMA_DECODE,  /* T_DEC cycles after the fetch */
    CHIPSIM_DMA_READ,    /* source read burst of the current chunk */
    CHIPSIM_DMA_WRITE,   /* destination write burst of the current chunk */
} ChipsimDmaPhase;

typedef enum ChipsimDmaFaultKind {
    CHIPSIM_DMA_FAULT_NONE,
    CHIPSIM_DMA_FAULT_DESC,
    CHIPSIM_DMA_FAULT_SRC,
    CHIPSIM_DMA_FAULT_DST,
} ChipsimDmaFaultKind;

typedef struct ChipsimDmaChannel {
    /* Software-visible registers */
    uint32_t ctrl;        /* ENABLE, DESC_IRQ_ALL, BURST (START/ABORT read 0) */
    uint32_t status;      /* BUSY, DONE, ERROR, ERR_CODE */
    uint64_t desc_head;   /* CH_DESC_HI:LO */
    uint64_t cur_desc;    /* CH_CUR_DESC: also the engine's "cur" pointer */
    uint32_t bytes_done;
    uint32_t desc_count;

    /* Engine state, meaningful while BUSY */
    uint32_t phase;       /* ChipsimDmaPhase */
    int64_t t_start;      /* QEMU_CLOCK_VIRTUAL ns of the START write */
    int64_t t_end;        /* ns at which the current phase ends */
    uint32_t burst;       /* BURST sampled at the descriptor fetch */
    uint64_t src;         /* latched descriptor */
    uint64_t dst;
    uint64_t next;
    uint32_t len;
    uint32_t flags;
    uint32_t pos;         /* bytes of this descriptor already written */
    uint32_t chunk;       /* size n of the chunk in flight */
    uint8_t buf[CHIPSIM_DMA_MAX_CHUNK]; /* its source bytes, once read */

    /*
     * Fault injection (spec 9). Each channel has its own PRNG stream so the
     * faults a channel sees do not depend on how channels interleave.
     */
    uint32_t fault_prng;
    uint32_t fault_countdown; /* clean accesses before the next fault */

    /* Not migrated: cached time of the next timer wake-up, -1 = stale */
    int64_t wake;
} ChipsimDmaChannel;

struct ChipsimDmaState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *downstream;
    AddressSpace as;
    QEMUTimer *timer;
    qemu_irq irq[CSDMA_NUM_CH];
    bool irq_level[CSDMA_NUM_CH];

    uint32_t irq_status;
    /* Virtual time each IRQ_STATUS bit was last set, for set-wins (4.4) */
    int64_t irq_set_ns[32];
    uint32_t irq_mask;
    uint64_t perf_cycles;
    uint64_t perf_bytes;
    ChipsimDmaChannel ch[CSDMA_NUM_CH];

    /* Migration: virtual time at save, to rebase the engine's timestamps */
    int64_t saved_clock_ns;

    /* Properties */
    uint32_t lat_rd;
    uint32_t lat_wr;
    char *fault_kind_str;
    uint32_t fault_kind;      /* ChipsimDmaFaultKind parsed from the above */
    uint32_t fault_rate;      /* percent of accesses of fault_kind that fail */
    uint32_t fault_seed;
};

#endif /* HW_DMA_CHIPSIM_DMA_H */
