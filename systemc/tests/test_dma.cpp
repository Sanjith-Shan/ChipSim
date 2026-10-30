// SPDX-License-Identifier: MIT
// Unit tests for the SystemC DMA models. Usage: chipsim_sc_tests <case> <lt|at>
//
// Expected times are hand-computed from REGISTERS.md 5.1 (default LAT_RD = LAT_WR = 2,
// T_DEC = 2, 10 ns per cycle); the arithmetic is written next to each number.
// A descriptor costs (LAT_RD + 4) + T_DEC = 8 cycles before its first chunk, and a chunk
// of b beats costs LAT_RD + LAT_WR + 2b = 4 + 2b cycles.
#include <algorithm>
#include <iostream>
#include <random>
#include <vector>

#include "harness.h"
#include "platform.h"
#include "vec.h"

using namespace chipsim;
using sc_core::SC_NS;
using sc_core::sc_time;

namespace {

constexpr std::uint64_t RAM = CSDMA_VEC_RAM_BASE;
constexpr std::uint64_t RAM_END = RAM + CSDMA_VEC_RAM_SIZE;
constexpr std::uint64_t FAULT = CSDMA_VEC_FAULT_BASE;
constexpr std::uint64_t DESC = RAM + 0x1000;  // descriptor table
constexpr std::uint64_t SRC = RAM + 0x10000;
constexpr std::uint64_t DST = RAM + 0x20000;

constexpr std::uint64_t cyc(std::uint64_t n) { return n * CSDMA_CLK_PERIOD_NS; }  // -> ns
constexpr std::uint32_t err_status(unsigned code) {
    return CSDMA_CH_STATUS_ERROR | (code << CSDMA_CH_STATUS_ERR_SHIFT);
}

// REGISTERS.md 5.1 written out directly: cycles for one descriptor, one channel busy.
std::uint64_t ref_desc_cycles(std::uint64_t src, std::uint64_t dst, std::uint32_t len,
                              unsigned burst, unsigned lat_rd = 2, unsigned lat_wr = 2) {
    const std::uint64_t max_chunk = 8u << std::min(burst, 4u);
    std::uint64_t cycles = lat_rd + 4 + CSDMA_T_DEC;
    while (len) {
        const std::uint64_t n = std::min<std::uint64_t>(
            {max_chunk, len, 4096 - src % 4096, 4096 - dst % 4096});
        cycles += lat_rd + lat_wr + 2 * ((n + 7) / 8);
        src += n;
        dst += n;
        len -= static_cast<std::uint32_t>(n);
    }
    return cycles;
}

struct Edge {
    unsigned ch;
    bool level;
    std::uint64_t t;
    bool operator==(const Edge& o) const { return ch == o.ch && level == o.level && t == o.t; }
};

Style parse_style(const std::string& s) {
    return s == "at" ? Style::at : Style::lt;
}

PlatformConfig with_style(PlatformConfig cfg, Style style) {
    cfg.style = style;
    return cfg;
}

// One vector platform plus convenience accessors.
class Rig {
public:
    VecPlatform p;
    Testbench tb;
    std::vector<Edge> edges;

    Rig(const char* name, const std::string& style, PlatformConfig cfg = {})
        : p(name, with_style(cfg, parse_style(style))), tb(p) {
        tb.on_irq_edge([this](unsigned ch, bool level) {
            edges.push_back({ch, level, sim_now_ns()});
        });
    }

    std::uint32_t reg(std::uint32_t off) { return tb.read(off); }
    void set(std::uint32_t off, std::uint32_t val) { tb.write(off, val); }
    std::uint32_t ch_reg(unsigned ch, std::uint32_t r) { return reg(CSDMA_CH_REG(ch, r)); }
    std::uint32_t status(unsigned ch) { return ch_reg(ch, CSDMA_CH_STATUS); }
    std::uint64_t perf_cycles() {
        return reg(CSDMA_PERF_CYCLES_LO) | std::uint64_t(reg(CSDMA_PERF_CYCLES_HI)) << 32;
    }
    std::uint64_t perf_bytes() {
        return reg(CSDMA_PERF_BYTES_LO) | std::uint64_t(reg(CSDMA_PERF_BYTES_HI)) << 32;
    }

    void desc(std::uint64_t at, std::uint64_t src, std::uint64_t dst, std::uint32_t len,
              std::uint32_t flags, std::uint64_t next = 0) {
        std::vector<unsigned char> raw(CSDMA_DESC_SIZE);
        auto put = [&raw](unsigned off, std::uint64_t v, unsigned bytes) {
            for (unsigned i = 0; i < bytes; ++i)
                raw[off + i] = static_cast<unsigned char>(v >> (8 * i));
        };
        put(CSDMA_DESC_SRC, src, 8);
        put(CSDMA_DESC_DST, dst, 8);
        put(CSDMA_DESC_LEN, len, 4);
        put(CSDMA_DESC_FLAGS, flags, 4);
        put(CSDMA_DESC_NEXT, next, 8);
        tb.mem_write(at, raw);
    }

    void start(unsigned ch, std::uint64_t head, unsigned burst, std::uint32_t extra_ctrl = 0) {
        set(CSDMA_CH_REG(ch, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(head));
        set(CSDMA_CH_REG(ch, CSDMA_CH_DESC_HI), static_cast<std::uint32_t>(head >> 32));
        set(CSDMA_CH_REG(ch, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START |
                                                 (burst << CSDMA_CH_CTRL_BURST_SHIFT) |
                                                 extra_ctrl);
    }

    void fill(std::uint64_t addr, unsigned len, unsigned char byte) {
        tb.mem_write(addr, std::vector<unsigned char>(len, byte));
    }
    std::vector<unsigned char> mem(std::uint64_t addr, unsigned len) {
        return tb.mem_read(addr, len);
    }

    void run_to(std::uint64_t t_ns) {
        CHECK(t_ns >= sim_now_ns());
        tb.advance(sc_time(static_cast<double>(t_ns - sim_now_ns()), SC_NS));
    }
};

std::vector<unsigned char> pattern(unsigned len, std::uint32_t seed) {
    return xorshift_fill(seed, len);
}

// Starts a single-descriptor copy of `len` bytes SRC -> DST on channel 0.
void simple_copy(Rig& r, unsigned len, unsigned burst, std::uint32_t seed = 7) {
    r.tb.mem_write(SRC, pattern(len, seed));
    r.desc(DESC, SRC, DST, len, CSDMA_DESC_F_LAST);
    r.start(0, DESC, burst);
}

// Runs one failing single-descriptor transfer and checks code and detection time.
void expect_failure(Rig& r, unsigned code, std::uint64_t t_fail) {
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0));
    r.start(0, DESC, 4);
    if (t_fail > 0) {
        r.run_to(t_fail - cyc(1));
        CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    }
    r.run_to(t_fail);
    CHECK_EQ(r.status(0), err_status(code));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(0));
    CHECK(r.edges == (std::vector<Edge>{{0, true, t_fail}}));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(DESC));
    CHECK_EQ(r.perf_cycles(), t_fail / CSDMA_CLK_PERIOD_NS);
}

}  // namespace

// ---------------------------------------------------------------- registers

TEST_CASE(reset_values) {
    Rig r("p", style);
    for (std::uint32_t off = 0; off < CSDMA_REG_SIZE; off += 4) {
        std::uint32_t expect = 0;
        if (off == CSDMA_ID) expect = CSDMA_ID_VALUE;
        if (off == CSDMA_VERSION) expect = CSDMA_VERSION_VALUE;
        if (off == CSDMA_CAPS) expect = CSDMA_CAPS_VALUE;
        CHECK_EQ(r.reg(off), expect);
    }
    for (unsigned ch = 0; ch < CSDMA_NUM_CH; ++ch)
        CHECK(!r.p.irq[ch].read());
}

TEST_CASE(ctrl_semantics) {
    Rig r("p", style);
    // Only ENABLE, DESC_IRQ_ALL and BURST read back; START and ABORT read 0.
    r.set(CSDMA_CH_REG(1, CSDMA_CH_CTRL), 0xFFFFFFFF & ~CSDMA_CH_CTRL_START);
    CHECK_EQ(r.ch_reg(1, CSDMA_CH_CTRL), CSDMA_CH_CTRL_RW_MASK);
    // ABORT while idle is ignored.
    CHECK_EQ(r.status(1), 0u);
    // DESC_HI keeps only bits [7:0] (ADDR_BITS = 40).
    r.set(CSDMA_CH_REG(1, CSDMA_CH_DESC_HI), 0xFFFFFFFF);
    CHECK_EQ(r.ch_reg(1, CSDMA_CH_DESC_HI), CSDMA_CH_DESC_HI_MASK);
    // Writes to read-only registers are ignored.
    r.set(CSDMA_ID, 0);
    r.set(CSDMA_CH_REG(1, CSDMA_CH_BYTES_DONE), 5);
    CHECK_EQ(r.reg(CSDMA_ID), CSDMA_ID_VALUE);
    CHECK_EQ(r.ch_reg(1, CSDMA_CH_BYTES_DONE), 0u);

    // START without ENABLE is ignored.
    r.tb.mem_write(SRC, pattern(64, 1));
    r.desc(DESC, SRC, DST, 64, CSDMA_DESC_F_LAST);
    r.set(CSDMA_CH_REG(0, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(DESC));
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_START);
    r.run_to(cyc(100));
    CHECK_EQ(r.status(0), 0u);

    // ENABLE and START in one write: honoured (ENABLE is stored first).
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START |
                                              (4u << CSDMA_CH_CTRL_BURST_SHIFT));
    const std::uint64_t t0 = sim_now_ns();
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    // While BUSY: DESC_LO/HI writes are ignored, clearing ENABLE does not stop it, and a
    // second START is ignored.
    r.set(CSDMA_CH_REG(0, CSDMA_CH_DESC_LO), 0x1234);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(DESC));
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), 4u << CSDMA_CH_CTRL_BURST_SHIFT);
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_START);
    r.run_to(t0 + cyc(28) - cyc(1));  // 8 + (4 + 2 * 8) = 28 cycles
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(t0 + cyc(28));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK(r.mem(DST, 64) == pattern(64, 1));
}

TEST_CASE(w1c) {
    Rig r("p", style);
    // DONE on channel 0, ERR (DESC_ALIGN, immediate) on channel 2.
    simple_copy(r, 8, 0);
    r.start(2, DESC + 8, 0);
    r.run_to(cyc(100));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0) | CSDMA_IRQ_ERR(2));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0) | 0xF0F0F0F0);  // other bits: no effect
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(2));
    r.set(CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), 0u);
    // Clearing IRQ_STATUS leaves CH_STATUS alone.
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(r.status(2), err_status(CSDMA_ERR_DESC_ALIGN));
    // 4.4 set wins over clear: a W1C at the instant the bit is set leaves it set.
    const std::uint64_t t0 = sim_now_ns();
    simple_copy(r, 64, 4);  // DONE at t0 + 28 cycles
    r.run_to(t0 + cyc(28));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));
    r.run_to(t0 + cyc(29));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), 0u);
    // IRQ_MASK keeps only the valid bits.
    r.set(CSDMA_IRQ_MASK, 0xFFFFFFFF);
    CHECK_EQ(r.reg(CSDMA_IRQ_MASK), CSDMA_IRQ_VALID_MASK);
}

TEST_CASE(irq_mask) {
    Rig r("p", style);
    simple_copy(r, 64, 4);                  // DONE at 28 cycles, mask still 0
    r.run_to(cyc(50));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));
    CHECK(r.edges.empty());
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DESC(0));  // other bit of the same channel: still low
    r.run_to(cyc(60));
    CHECK(r.edges.empty());
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));  // line rises at the instant of the write
    r.run_to(cyc(70));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0));  // and falls when the status is cleared
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(60)}, {0, false, cyc(70)}}));
    CHECK(!r.p.irq[0].read());
}

// ---------------------------------------------------------------- transfers

TEST_CASE(single_transfer) {
    Rig r("p", style);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));
    simple_copy(r, 64, 4);  // one chunk of 8 beats: 8 + (4 + 16) = 28 cycles
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(cyc(28) - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    CHECK(r.edges.empty());
    r.run_to(cyc(28));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(28)}}));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 64u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_COUNT), 1u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(DESC));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_HI), 0u);
    CHECK_EQ(r.perf_cycles(), 28u);
    CHECK_EQ(r.perf_bytes(), 64u);
    CHECK(r.mem(DST, 64) == pattern(64, 7));
    CHECK(r.mem(DST + 64, 8) == std::vector<unsigned char>(8, 0));
}

TEST_CASE(chain_desc_irq) {
    Rig r("p", style);
    const std::uint64_t d0 = DESC, d1 = DESC + 0x40, d2 = DESC + 0x100;
    r.tb.mem_write(SRC, pattern(512, 3));
    r.desc(d0, SRC, DST, 256, 0, d1);                     // 8 chunks of 4 beats: 8 + 8 * 12 = 104
    r.desc(d1, SRC + 256, DST + 256, 8, CSDMA_DESC_F_IRQ, d2);  // 8 + 6 = 14
    r.desc(d2, SRC + 264, DST + 264, 20, CSDMA_DESC_F_LAST);    // 3 beats: 8 + 10 = 18
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DESC(0) | CSDMA_IRQ_DONE(0));
    r.start(0, d0, 2);

    r.run_to(cyc(104) - 1);  // first descriptor not yet complete
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_COUNT), 0u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 224u);  // 7 chunks of 32 bytes
    r.run_to(cyc(104));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_COUNT), 1u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(d1));  // fetch began
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), 0u);  // d0 has no IRQ flag
    r.run_to(cyc(118));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DESC(0));
    r.run_to(cyc(120));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_DESC(0));
    r.run_to(cyc(136));  // 104 + 14 + 18
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_COUNT), 3u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 284u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(d2));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(118)}, {0, false, cyc(120)},
                                        {0, true, cyc(136)}}));
    CHECK(r.mem(DST, 284) == pattern(284, 3));

    // DESC_IRQ_ALL: DESC and DONE rise together at the end of the last descriptor.
    r.set(CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    r.desc(d0, SRC, DST, 8, CSDMA_DESC_F_LAST);
    const std::uint64_t t0 = sim_now_ns();
    r.start(0, d0, 0, CSDMA_CH_CTRL_DESC_IRQ_ALL);
    r.run_to(t0 + cyc(14));
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_DESC(0) | CSDMA_IRQ_DONE(0));
}

TEST_CASE(chunking_4k) {
    Rig r("p", style);
    // Source 24 bytes below a page boundary, destination 8 bytes into a page.
    const std::uint64_t src = SRC + 0x1000 - 24, dst = DST + 8;
    r.tb.mem_write(src, pattern(100, 5));
    r.desc(DESC, src, dst, 100, CSDMA_DESC_F_LAST);
    r.start(0, DESC, 4);
    // Chunk 1: min(128, 100, 24, 4088) = 24 bytes, 3 beats: 4 + 6 = 10 cycles.
    // Chunk 2: min(128, 76, 4096, 4064) = 76 bytes, 10 beats: 4 + 20 = 24 cycles.
    r.run_to(cyc(8 + 10) - 1);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 0u);
    r.run_to(cyc(8 + 10));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 24u);
    r.run_to(cyc(8 + 10 + 24) - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(cyc(42));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(ref_desc_cycles(src, dst, 100, 4), 42u);
    CHECK(r.mem(dst, 100) == pattern(100, 5));
}

TEST_CASE(burst_sizes) {
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(256, 9));
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    // 256 bytes with BURST = b: chunks of min(2^b, 16) beats.
    const std::uint64_t expect[8] = {
        8 + 32 * 6,   // 1 beat:  32 chunks * (4 + 2)
        8 + 16 * 8,   // 2 beats: 16 chunks * (4 + 4)
        8 + 8 * 12,   // 4 beats
        8 + 4 * 20,   // 8 beats
        8 + 2 * 36,   // 16 beats
        8 + 2 * 36,   // 5..7 behave as 4
        8 + 2 * 36,
        8 + 2 * 36};
    for (unsigned burst = 0; burst < 8; ++burst) {
        r.fill(DST, 256, 0);
        const std::uint64_t t0 = sim_now_ns();
        r.start(0, DESC, burst);
        CHECK_EQ(r.ch_reg(0, CSDMA_CH_CTRL) >> CSDMA_CH_CTRL_BURST_SHIFT & 7, burst);
        r.run_to(t0 + cyc(expect[burst]) - 1);
        CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
        r.run_to(t0 + cyc(expect[burst]));
        CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
        CHECK(r.mem(DST, 256) == pattern(256, 9));
        CHECK_EQ(ref_desc_cycles(SRC, DST, 256, burst), expect[burst]);
    }
}

TEST_CASE(perf_counters) {
    Rig r("p", style);
    simple_copy(r, 64, 4);  // 28 cycles
    r.run_to(cyc(40));
    r.start(0, DESC, 4);    // again: another 28 cycles, 64 bytes
    r.run_to(cyc(80));
    CHECK_EQ(r.perf_cycles(), 56u);
    CHECK_EQ(r.perf_bytes(), 128u);
    CHECK_EQ(r.reg(CSDMA_PERF_CYCLES_HI), 0u);
    // CH_BYTES_DONE restarts at every START, PERF_BYTES does not.
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 64u);
    // A failure also adds its busy time: DESC_BUSERR after 6 cycles.
    r.start(0, FAULT, 4);
    r.run_to(cyc(100));
    CHECK_EQ(r.status(0), err_status(CSDMA_ERR_DESC_BUSERR));
    CHECK_EQ(r.perf_cycles(), 62u);
    r.set(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
    CHECK_EQ(r.perf_cycles(), 0u);
    CHECK_EQ(r.perf_bytes(), 0u);
}

TEST_CASE(overlap_forward) {
    Rig r("p", style);
    const auto words = pattern(40, 11);
    // 8-byte chunks: each chunk reads what the previous one wrote, so word 0 propagates.
    r.tb.mem_write(SRC, words);
    r.desc(DESC, SRC, SRC + 8, 32, CSDMA_DESC_F_LAST);
    r.start(0, DESC, 0);
    r.run_to(cyc(1000));
    std::vector<unsigned char> expect(words.begin(), words.begin() + 8);
    for (int i = 0; i < 4; ++i)
        expect.insert(expect.end(), words.begin(), words.begin() + 8);
    CHECK(r.mem(SRC, 40) == expect);
    // One 32-byte chunk: all source bytes are read first, so the words shift by one.
    r.tb.mem_write(SRC, words);
    r.start(0, DESC, 2);
    r.run_to(cyc(2000));
    expect.assign(words.begin(), words.begin() + 8);
    expect.insert(expect.end(), words.begin(), words.begin() + 32);
    CHECK(r.mem(SRC, 40) == expect);
}

// ---------------------------------------------------------------- errors

TEST_CASE(err_desc_buserr) {
    Rig r("p", style);
    r.desc(DESC, SRC, DST, 64, CSDMA_DESC_F_LAST, 0);
    // Head outside RAM: the fetch burst ends after LAT_RD + 4 = 6 cycles.
    r.set(CSDMA_CH_REG(0, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(FAULT));
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0));
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START);
    r.run_to(cyc(5));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(cyc(6));
    CHECK_EQ(r.status(0), err_status(CSDMA_ERR_DESC_BUSERR));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(FAULT));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(6)}}));
}

TEST_CASE(err_src_buserr) {
    Rig r("p", style);
    r.desc(DESC, FAULT, DST, 64, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_SRC_BUSERR, cyc(8 + 10));  // read burst of 8 beats: 2 + 8
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 0u);
}

TEST_CASE(err_src_above_40_bits) {
    Rig r("p", style);
    // RAM address with bit 40 set: a bus error, not an alias of RAM (REGISTERS.md 3).
    r.tb.mem_write(SRC, pattern(64, 1));
    r.desc(DESC, SRC | (std::uint64_t(1) << 40), DST, 64, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_SRC_BUSERR, cyc(18));
}

TEST_CASE(err_dst_buserr) {
    Rig r("p", style);
    // Destination 64 bytes below the end of RAM, 128 bytes long, BURST = 4:
    // chunk 1 = 64 bytes (to the page boundary) lands in RAM: 8 + (4 + 16) = 28 cycles;
    // chunk 2 = 64 bytes past RAM: its write burst ends 20 cycles later, at 48.
    r.tb.mem_write(SRC, pattern(128, 2));
    r.desc(DESC, SRC, RAM_END - 64, 128, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_DST_BUSERR, cyc(48));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 64u);
    CHECK_EQ(r.perf_bytes(), 64u);
    CHECK(r.mem(RAM_END - 64, 64) == pattern(64, 2));
}

TEST_CASE(atomic_src_error) {
    Rig r("p", style);
    // Source runs off the end of RAM after 64 bytes. Chunk 1 is written; chunk 2 fails
    // its read and must write nothing (4.1).
    r.tb.mem_write(RAM_END - 64, pattern(64, 4));
    r.fill(DST, 128, 0xEE);
    r.desc(DESC, RAM_END - 64, DST, 128, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_SRC_BUSERR, cyc(8 + 20 + 10));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 64u);
    CHECK(r.mem(DST, 64) == pattern(64, 4));
    CHECK(r.mem(DST + 64, 64) == std::vector<unsigned char>(64, 0xEE));
}

TEST_CASE(err_desc_align) {
    Rig r("p", style);
    r.desc(DESC, SRC, DST, 64, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0));
    r.run_to(cyc(3));
    r.start(0, DESC + 8, 4);  // detected at the instant the fetch would begin
    CHECK_EQ(r.status(0), err_status(CSDMA_ERR_DESC_ALIGN));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_CUR_DESC_LO), static_cast<std::uint32_t>(DESC + 8));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(3)}}));
    CHECK_EQ(r.perf_cycles(), 0u);
}

TEST_CASE(err_zero_len) {
    Rig r("p", style);
    // len 0 and a misaligned source: ZERO_LEN wins, at the end of decode (6 + 2 cycles).
    r.desc(DESC, SRC + 4, DST, 0, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_ZERO_LEN, cyc(8));
}

TEST_CASE(err_addr_align) {
    Rig r("p", style);
    r.desc(DESC, SRC, DST + 4, 64, CSDMA_DESC_F_LAST);
    expect_failure(r, CSDMA_ERR_ADDR_ALIGN, cyc(8));
}

TEST_CASE(err_chain_len) {
    Rig r("p", style);
    // A descriptor whose `next` is itself: 256 complete (8 + 6 = 14 cycles each), then the
    // 257th fetch fails at the instant it would begin.
    r.tb.mem_write(SRC, pattern(8, 6));
    r.desc(DESC, SRC, DST, 8, 0, DESC);
    expect_failure(r, CSDMA_ERR_CHAIN_LEN, cyc(256 * 14));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_DESC_COUNT), 256u);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 256u * 8);
}

// ---------------------------------------------------------------- abort and reset

// 256 bytes, BURST = 4: two chunks of 16 beats (36 cycles each).
//   chunk 1: read [8, 26), write [26, 44)   chunk 2: read [44, 62), write [62, 80)
// The spec (4.3) leaves the in-flight chunk's destination undefined once its write burst
// has begun; these models are stricter and write nothing, which the checks below pin.
void abort_case(Rig& r, std::uint64_t t_abort, std::uint32_t expect_bytes) {
    r.tb.mem_write(SRC, pattern(256, 8));
    r.fill(DST, 256, 0xEE);
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0) | CSDMA_IRQ_DONE(0));
    r.start(0, DESC, 4);
    r.run_to(t_abort);
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ABORT);
    CHECK_EQ(r.status(0), err_status(CSDMA_ERR_ABORTED));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), expect_bytes);
    CHECK_EQ(r.perf_cycles(), t_abort / CSDMA_CLK_PERIOD_NS);
    CHECK(r.edges == (std::vector<Edge>{{0, true, t_abort}}));
    r.run_to(cyc(200));  // nothing more happens
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), expect_bytes);
    CHECK_EQ(r.perf_bytes(), expect_bytes);
    CHECK(r.mem(DST, expect_bytes) == pattern(expect_bytes, 8));
    CHECK(r.mem(DST + expect_bytes, 256 - expect_bytes) ==
          std::vector<unsigned char>(256 - expect_bytes, 0xEE));
    CHECK(r.edges.size() == 1);
}

void abort_case(const std::string& style, std::uint64_t t_abort, std::uint32_t expect_bytes) {
    Rig r("p", style);
    abort_case(r, t_abort, expect_bytes);
}

TEST_CASE(abort_mid_read) {
    abort_case(style, cyc(20), 0);  // chunk 1's read burst: nothing completed yet
}

TEST_CASE(abort_mid_write) {
    abort_case(style, cyc(70), 128);  // chunk 2's data is already on its way
}

TEST_CASE(abort_at_chunk_end) {
    Rig p("p", style), q("q", style);
    abort_case(p, cyc(44), 128);  // chunk 1 completes at this instant: it counts
    // Abort at the instant the last chunk completes: the channel is already DONE.
    const std::uint64_t t0 = sim_now_ns();
    simple_copy(q, 64, 4);
    q.run_to(t0 + cyc(28));
    q.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ABORT);
    CHECK_EQ(q.status(0), CSDMA_CH_STATUS_DONE);
}

TEST_CASE(abort_and_restart) {
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(256, 8));
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0) | CSDMA_IRQ_DONE(0));
    r.start(0, DESC, 4);
    r.run_to(cyc(70));
    // ABORT is applied before START in the same write: the channel restarts at once.
    // LT: the new run has reference timing (80 cycles), done at 150.
    // AT: chunk 2's write burst [62, 80) cannot be recalled (5.2 "Leftover bursts"), so
    // the first fetch of the new run waits for it: done at 80 + 80 = 160.
    const std::uint64_t done = style == "at" ? 160 : 150;
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT |
                                              CSDMA_CH_CTRL_START |
                                              (4u << CSDMA_CH_CTRL_BURST_SHIFT));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    CHECK_EQ(r.reg(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(0));
    r.run_to(cyc(75));
    r.set(CSDMA_IRQ_STATUS, CSDMA_IRQ_ERR(0));
    r.run_to(cyc(done) - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(cyc(done));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 256u);
    CHECK_EQ(r.perf_cycles(), done);  // 70 before the abort, the rest after the restart
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(70)}, {0, false, cyc(75)},
                                        {0, true, cyc(done)}}));
    CHECK(r.mem(DST, 256) == pattern(256, 8));
}

TEST_CASE(abort_restart_at_chunk_boundary) {
    // ABORT|START at 44 cycles, the instant chunk 1 completes and chunk 2's read burst
    // would begin. Chunk 1 counts (4.4); chunk 2's read never reaches the bus, so there
    // is no leftover burst in either style: the restart takes the full 80 cycles.
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(256, 8));
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));
    r.start(0, DESC, 4);
    r.run_to(cyc(44));
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT |
                                              CSDMA_CH_CTRL_START |
                                              (4u << CSDMA_CH_CTRL_BURST_SHIFT));
    CHECK_EQ(r.perf_bytes(), 128u);
    r.run_to(cyc(200));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(44 + 80)}}));
    CHECK_EQ(r.perf_cycles(), 44u + 80u);
}

TEST_CASE(same_instant_start_competes) {
    // 5.2: at 80 ns channel 0's chunk read (after fetch [0,60) and decode) and channel 1's
    // first fetch (START written at 80 ns) are raised together. The pointer is 1 after
    // channel 0's fetch grant, so in AT channel 1 goes first: its fetch [80,140) ends in
    // DESC_BUSERR, channel 0 reads [140,200) and writes [200,260). LT has no contention:
    // channel 0 is done at 8 + (4 + 8) = 20 cycles. Same as tests/vec_at/same_instant_start.vec.
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(32, 7));
    r.desc(DESC, SRC, DST, 32, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0) | CSDMA_IRQ_DONE(1) | CSDMA_IRQ_ERR(0) |
                              CSDMA_IRQ_ERR(1));
    r.start(0, DESC, 4);
    r.run_to(cyc(8));
    r.start(1, FAULT, 4);
    r.run_to(cyc(100));
    const bool at = style == "at";
    CHECK(r.edges == (std::vector<Edge>{{1, true, cyc(14)}, {0, true, cyc(at ? 26 : 20)}}));
    CHECK_EQ(r.status(1), err_status(CSDMA_ERR_DESC_BUSERR));
    CHECK_EQ(r.perf_cycles(), at ? 6u + 26u : 6u + 20u);
    CHECK(r.mem(DST, 32) == pattern(32, 7));
}

TEST_CASE(abort_leftover_burst) {
    // Channel 0 is aborted at 70 cycles, 8 cycles into chunk 2's write burst [62, 80);
    // channel 1 starts an 8-byte copy at the same instant (8 + 6 = 14 cycles alone).
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(256, 8));
    r.fill(DST, 256, 0xEE);
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    r.tb.mem_write(SRC + 0x1000, pattern(8, 9));
    r.desc(DESC + 0x100, SRC + 0x1000, DST + 0x1000, 8, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(1));
    r.start(0, DESC, 4);
    r.run_to(cyc(70));
    r.set(CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ABORT);
    r.start(1, DESC + 0x100, 0);
    // LT has no bus contention: done at 84. AT: the leftover burst holds the bus until 80
    // (5.2), so channel 1's fetch starts there: done at 94.
    const std::uint64_t done = style == "at" ? 94 : 84;
    r.run_to(cyc(200));
    CHECK(r.edges == (std::vector<Edge>{{1, true, cyc(done)}}));
    // The leftover burst's data never reached memory, nor was it counted.
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 128u);
    CHECK(r.mem(DST + 128, 128) == std::vector<unsigned char>(128, 0xEE));
    CHECK(r.mem(DST + 0x1000, 8) == pattern(8, 9));
}

TEST_CASE(soft_reset_mid_transfer) {
    Rig r("p", style);
    r.tb.mem_write(SRC, pattern(256, 8));
    r.fill(DST, 256, 0xEE);
    r.desc(DESC, SRC, DST, 256, CSDMA_DESC_F_LAST);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
    // Channel 1 fails at once and holds its ERR line high.
    r.start(1, DESC + 4, 0);
    r.start(0, DESC, 4);
    r.run_to(cyc(70));  // chunk 2 write in flight
    r.set(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
    for (std::uint32_t off = 0x00C; off < CSDMA_REG_SIZE; off += 4)
        CHECK_EQ(r.reg(off), 0u);
    CHECK(r.edges == (std::vector<Edge>{{1, true, 0}, {1, false, cyc(70)}}));
    r.run_to(cyc(200));
    CHECK(r.mem(DST, 128) == pattern(128, 8));
    CHECK(r.mem(DST + 128, 128) == std::vector<unsigned char>(128, 0xEE));
    // The block works normally afterwards.
    r.start(0, DESC, 4);
    r.run_to(cyc(280));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(r.perf_cycles(), 80u);
    CHECK(r.mem(DST, 256) == pattern(256, 8));
}

// ---------------------------------------------------------------- parameters, DMI

TEST_CASE(lat_params_and_dmi_invalidation) {
    PlatformConfig cfg;
    cfg.lat_rd = 3;
    cfg.lat_wr = 1;
    Rig r("p", style, cfg);
    // (3 + 4) + 2 + (3 + 1 + 2 * 8) = 29 cycles
    simple_copy(r, 64, 4);
    r.run_to(cyc(29) - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(cyc(29));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    // New latencies while idle. The LT engine holds a DMI pointer whose latency the bus
    // computed from the old values; the bus must invalidate it. (5 + 4) + 2 + (5 + 7 + 16).
    r.p.bus.set_latency(5, 7);
    const std::uint64_t t0 = sim_now_ns();
    r.start(0, DESC, 4);
    r.run_to(t0 + cyc(39) - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(t0 + cyc(39));
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK_EQ(ref_desc_cycles(SRC, DST, 64, 4, 5, 7), 39u);
    // LAT_RD and LAT_WR must be at least 1 (REGISTERS.md 5).
    bool rejected = false;
    try {
        r.p.bus.set_latency(0, 2);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    CHECK(rejected);
}

// ---------------------------------------------------------------- LT only

TEST_CASE(lt_large_quantum) {
    // README "Quantum": with a 1 us quantum the interrupt and the final state stay exact,
    // but progress registers read while BUSY run ahead of the reference.
    PlatformConfig cfg;
    cfg.quantum = sc_time(1, sc_core::SC_US);
    Rig r("p", "lt", cfg);
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));
    simple_copy(r, 4096, 4);  // 32 chunks of 16 beats: 8 + 32 * 36 = 1160 cycles
    r.run_to(cyc(10));
    // Reference: no chunk has completed yet (the first completes at 44 cycles).
    CHECK(r.ch_reg(0, CSDMA_CH_BYTES_DONE) > 0u);
    r.run_to(cyc(1160));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(1160)}}));
    CHECK_EQ(r.ch_reg(0, CSDMA_CH_BYTES_DONE), 4096u);
    CHECK_EQ(r.perf_cycles(), 1160u);
    CHECK(r.mem(DST, 4096) == pattern(4096, 7));
}

TEST_CASE(lt_no_dmi) {
    // Same timing and data through b_transport only.
    PlatformConfig cfg;
    cfg.dmi = false;
    Rig r("p", "lt", cfg);
    simple_copy(r, 300, 3);
    const std::uint64_t t = cyc(ref_desc_cycles(SRC, DST, 300, 3));
    r.run_to(t - 1);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_BUSY);
    r.run_to(t);
    CHECK_EQ(r.status(0), CSDMA_CH_STATUS_DONE);
    CHECK(r.mem(DST, 300) == pattern(300, 7));
}

// ---------------------------------------------------------------- AT only: contention

namespace {

// Starts `n` channels at t = 0, each copying 8 bytes (fetch 6, decode 2, read 3, write 3)
// and returns the bursts seen on the master port.
std::vector<DmaAt::Burst> contention(Rig& r, unsigned n) {
    std::vector<DmaAt::Burst> bursts;
    r.p.dma_at()->observe_bursts([&bursts](const DmaAt::Burst& b) { bursts.push_back(b); });
    r.set(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
    for (unsigned ch = 0; ch < n; ++ch) {
        const std::uint64_t desc = DESC + ch * 0x100;
        r.tb.mem_write(SRC + ch * 0x100, pattern(8, ch + 1));
        r.desc(desc, SRC + ch * 0x100, DST + ch * 0x100, 8, CSDMA_DESC_F_LAST);
    }
    for (unsigned ch = 0; ch < n; ++ch)
        r.start(ch, DESC + ch * 0x100, 0);
    r.run_to(cyc(100));
    for (unsigned ch = 0; ch < n; ++ch) {
        CHECK_EQ(r.status(ch), CSDMA_CH_STATUS_DONE);
        CHECK(r.mem(DST + ch * 0x100, 8) == pattern(8, ch + 1));
    }
    // Bursts never overlap, and the bus never idles while someone waits.
    for (std::size_t i = 1; i < bursts.size(); ++i)
        CHECK(bursts[i].begin >= bursts[i - 1].end);
    return bursts;
}

std::vector<unsigned> grant_order(const std::vector<DmaAt::Burst>& bursts) {
    std::vector<unsigned> order;
    for (const auto& b : bursts)
        order.push_back(b.ch);
    return order;
}

}  // namespace

TEST_CASE(at_contention_2) {
    Rig r("p", "at");
    const auto bursts = contention(r, 2);
    // Hand schedule (cycles), round-robin from channel 0:
    //   [0,6) fetch ch0   [6,12) fetch ch1   [12,15) read ch0 (waiting since 8)
    //   [15,18) read ch1 (waiting since 14; ch0's write request at 15 loses: ch0 was last)
    //   [18,21) write ch0 -> done 21   [21,24) write ch1 -> done 24
    CHECK(grant_order(bursts) == (std::vector<unsigned>{0, 1, 0, 1, 0, 1}));
    CHECK(bursts.back().end == sc_time(static_cast<double>(cyc(24)), SC_NS));
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(21)}, {1, true, cyc(24)}}));
    CHECK_EQ(r.perf_cycles(), 21u + 24u);
}

TEST_CASE(at_contention_4) {
    Rig r("p", "at");
    const auto bursts = contention(r, 4);
    // Fetches at [0,6) [6,12) [12,18) [18,24); each channel decodes for 2 cycles and then
    // waits. Reads go round-robin from ch0: [24,27) [27,30) [30,33) [33,36); a channel's
    // write request always arrives after the other channels' read requests, so writes
    // follow in the same order: [36,39) [39,42) [42,45) [45,48). Done at 39, 42, 45, 48.
    CHECK(grant_order(bursts) == (std::vector<unsigned>{0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3}));
    sc_time busy = sc_core::SC_ZERO_TIME;
    for (const auto& b : bursts)
        busy += b.end - b.begin;
    CHECK(busy == sc_time(static_cast<double>(cyc(48)), SC_NS));  // 4 * (6 + 3 + 3): the bus was never idle
    CHECK(r.edges == (std::vector<Edge>{{0, true, cyc(39)}, {1, true, cyc(42)},
                                        {2, true, cyc(45)}, {3, true, cyc(48)}}));
    CHECK_EQ(r.perf_cycles(), 39u + 42u + 45u + 48u);
}

namespace {

// Two AT DMA engines sharing one bus (two initiator ports), registers driven directly.
struct TwoMasters : sc_core::sc_module {
    tlm_utils::simple_initiator_socket<TwoMasters> reg_a, reg_b, mem;
    Memory ram;
    Bus bus;
    DmaAt a, b;
    sc_core::sc_vector<sc_core::sc_signal<bool>> irq_a, irq_b;

    explicit TwoMasters(sc_core::sc_module_name name)
        : sc_module(name), reg_a("reg_a"), reg_b("reg_b"), mem("mem"),
          ram("ram", RAM, CSDMA_VEC_RAM_SIZE), bus("bus", 2, 2), a("a"), b("b"),
          irq_a("irq_a", CSDMA_NUM_CH), irq_b("irq_b", CSDMA_NUM_CH) {
        a.master.bind(bus.targ_socket);
        b.master.bind(bus.targ_socket);
        mem.bind(bus.targ_socket);
        bus.init_socket.bind(ram.socket);
        bus.map(0, RAM, CSDMA_VEC_RAM_SIZE);
        reg_a.bind(a.regs);
        reg_b.bind(b.regs);
        a.irq.bind(irq_a);
        b.irq.bind(irq_b);
    }
};

}  // namespace

TEST_CASE(at_bus_two_masters) {
    TwoMasters m("m");
    std::vector<DmaAt::Burst> bursts;
    m.a.observe_bursts([&](const DmaAt::Burst& b) { bursts.push_back(b); });
    m.b.observe_bursts([&](const DmaAt::Burst& b) {
        bursts.push_back(b);
        bursts.back().ch += 10;  // tag master b
    });
    Testbench::settle();
    auto mem_write = [&](std::uint64_t addr, std::vector<unsigned char> bytes) {
        tlm::tlm_generic_payload t;
        t.set_command(tlm::TLM_WRITE_COMMAND);
        t.set_address(addr);
        t.set_data_ptr(bytes.data());
        t.set_data_length(static_cast<unsigned>(bytes.size()));
        t.set_streaming_width(static_cast<unsigned>(bytes.size()));
        CHECK_EQ(m.mem->transport_dbg(t), bytes.size());
    };
    auto reg_write = [](tlm_utils::simple_initiator_socket<TwoMasters>& s, std::uint32_t off,
                        std::uint32_t val) {
        unsigned char data[4] = {static_cast<unsigned char>(val), static_cast<unsigned char>(val >> 8),
                                 static_cast<unsigned char>(val >> 16),
                                 static_cast<unsigned char>(val >> 24)};
        tlm::tlm_generic_payload t;
        t.set_command(tlm::TLM_WRITE_COMMAND);
        t.set_address(off);
        t.set_data_ptr(data);
        t.set_data_length(4);
        t.set_streaming_width(4);
        sc_time d = sc_core::SC_ZERO_TIME;
        s->b_transport(t, d);
        Testbench::settle();
    };
    for (unsigned i = 0; i < 2; ++i) {
        std::vector<unsigned char> raw(CSDMA_DESC_SIZE, 0);
        const std::uint64_t src = SRC + i * 0x100, dst = DST + i * 0x100;
        for (unsigned k = 0; k < 8; ++k) {
            raw[CSDMA_DESC_SRC + k] = static_cast<unsigned char>(src >> (8 * k));
            raw[CSDMA_DESC_DST + k] = static_cast<unsigned char>(dst >> (8 * k));
        }
        raw[CSDMA_DESC_LEN] = 8;
        raw[CSDMA_DESC_FLAGS] = CSDMA_DESC_F_LAST;
        mem_write(DESC + i * 0x100, raw);
        mem_write(src, pattern(8, i + 1));
    }
    reg_write(m.reg_a, CSDMA_CH_REG(0, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(DESC));
    reg_write(m.reg_b, CSDMA_CH_REG(0, CSDMA_CH_DESC_LO), static_cast<std::uint32_t>(DESC + 0x100));
    for (auto* s : {&m.reg_a, &m.reg_b})
        reg_write(*s, CSDMA_CH_REG(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START);
    sc_core::sc_start(sc_time(static_cast<double>(cyc(100)), SC_NS));
    Testbench::settle();
    // The two masters' bursts are serialized on the bus exactly like two channels of
    // one engine: 6 bursts back to back (each granted at the previous one's last beat),
    // 24 cycles in all.
    CHECK_EQ(bursts.size(), 6u);
    std::sort(bursts.begin(), bursts.end(),
              [](const DmaAt::Burst& x, const DmaAt::Burst& y) { return x.begin < y.begin; });
    for (std::size_t i = 1; i < bursts.size(); ++i)
        CHECK(bursts[i].begin == bursts[i - 1].end);
    CHECK(bursts.back().end == sc_time(static_cast<double>(cyc(24)), SC_NS));
}

// ---------------------------------------------------------------- LT == AT

TEST_CASE(lt_equals_at_random) {
    // Both styles side by side in one simulation, fed identical random single-channel
    // work (chains, lengths, alignments, bursts, latencies, and sometimes an ABORT at a
    // random instant). Every irq edge, every register and the destination memory must
    // agree, and the completion time must match the 5.1 formula.
    Rig lt("lt", "lt"), at("at", "at");
    std::mt19937 rng(20261204);
    auto pick = [&rng](unsigned lo, unsigned hi) {
        return std::uniform_int_distribution<unsigned>(lo, hi)(rng);
    };
    for (unsigned scenario = 0; scenario < 40; ++scenario) {
        const unsigned lat_rd = pick(1, 4), lat_wr = pick(1, 4);
        lt.p.bus.set_latency(lat_rd, lat_wr);
        at.p.bus.set_latency(lat_rd, lat_wr);
        const unsigned ch = pick(0, 3), burst = pick(0, 7), ndesc = pick(1, 4);
        const std::uint32_t ctrl_extra = pick(0, 1) ? CSDMA_CH_CTRL_DESC_IRQ_ALL : 0;
        std::uint64_t total = 0, dst_lo = ~std::uint64_t(0), dst_hi = 0;
        for (Rig* r : {&lt, &at})
            r->fill(DST, 0x10000, 0);
        for (unsigned k = 0; k < ndesc; ++k) {
            const std::uint64_t src = SRC + k * 0x2000 + 8 * pick(0, 1023);
            const std::uint64_t dst = DST + k * 0x2000 + 8 * pick(0, 1023);
            const std::uint32_t len = pick(1, 1500);
            const std::uint32_t flags = (k + 1 == ndesc ? CSDMA_DESC_F_LAST : 0) |
                                        (pick(0, 1) ? CSDMA_DESC_F_IRQ : 0);
            const auto data = pattern(len, scenario * 8 + k + 1);
            for (Rig* r : {&lt, &at}) {
                r->tb.mem_write(src, data);
                r->desc(DESC + 32 * k, src, dst, len, flags, DESC + 32 * (k + 1));
            }
            total += ref_desc_cycles(src, dst, len, burst, lat_rd, lat_wr);
            dst_lo = std::min(dst_lo, dst);
            dst_hi = std::max(dst_hi, dst + len);
        }
        const bool abort = pick(0, 3) == 0;
        const std::uint64_t t0 = sim_now_ns();
        const std::uint64_t t_abort = t0 + cyc(pick(0, static_cast<unsigned>(total)));
        lt.edges.clear();
        at.edges.clear();
        const std::uint64_t perf_before = lt.perf_cycles();
        for (Rig* r : {&lt, &at}) {
            r->set(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
            r->start(ch, DESC, burst, ctrl_extra);
        }
        if (abort) {
            lt.run_to(t_abort);
            for (Rig* r : {&lt, &at})
                r->set(CSDMA_CH_REG(ch, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ABORT);
        }
        lt.run_to(t0 + cyc(total) + cyc(10));
        CHECK(lt.edges == at.edges);
        for (std::uint32_t off = 0; off < CSDMA_REG_SIZE; off += 4)
            CHECK_EQ(lt.reg(off), at.reg(off));
        const unsigned span = static_cast<unsigned>(dst_hi - dst_lo);
        CHECK(lt.mem(dst_lo, span) == at.mem(dst_lo, span));
        if (!abort || t_abort >= t0 + cyc(total)) {
            CHECK_EQ(lt.status(ch), CSDMA_CH_STATUS_DONE);
            CHECK_EQ(lt.perf_cycles() - perf_before, total);  // busy for exactly sum(T_desc)
        }
        for (Rig* r : {&lt, &at})
            r->set(CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    }
}

// ---------------------------------------------------------------- main

int sc_main(int argc, char* argv[]) {
    if (argc != 3 || !chipsim_test::registry().count(argv[1]) ||
        (std::string(argv[2]) != "lt" && std::string(argv[2]) != "at")) {
        std::cerr << "usage: chipsim_sc_tests <case> <lt|at>\ncases:";
        for (const auto& kv : chipsim_test::registry())
            std::cerr << ' ' << kv.first;
        std::cerr << '\n';
        return 2;
    }
    try {
        chipsim_test::registry()[argv[1]](argv[2]);
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << argv[1] << " (" << argv[2] << "): " << e.what() << '\n';
        return 1;
    }
    std::cout << "PASS " << argv[1] << " (" << argv[2] << ")\n";
    return 0;
}
