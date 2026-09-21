// SPDX-License-Identifier: MIT
//
// chipsim_rtl_test: self-checking unit tests for the DMA RTL.
//
// Every test builds a fresh CsdmaSim (RTL + AXI memory + AXI4-Lite BFM), drives it through
// registers only, and checks registers, memory, bus traffic and event times against the
// spec (docs/REGISTERS.md). SystemVerilog assertions run in every test (built with --assert);
// a failing assertion stops the binary with a non-zero status.
//
// The timing table printed at the end compares each measured event time (cycles from the edge
// that accepts the START write to the edge that raises the interrupt line) with the reference
// formula of spec 5.1.
//
//   chipsim_rtl_test [--filter substring] [--trace-dir DIR]

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "chipsim_dma_regs.h"
#include "csdma_sim.h"

namespace {

// ------------------------------------------------------------------------------------------
// Minimal check framework
// ------------------------------------------------------------------------------------------
int         g_checks = 0;
int         g_failed_checks = 0;
bool        g_test_failed = false;
std::string g_trace_dir;
std::string g_test_name;

void check_eq(uint64_t got, uint64_t want, const char* what, int line) {
  ++g_checks;
  if (got == want) return;
  ++g_failed_checks;
  g_test_failed = true;
  std::printf("    FAIL line %d: %s = 0x%" PRIx64 " (%" PRIu64 "), want 0x%" PRIx64 " (%" PRIu64 ")\n",
              line, what, got, got, want, want);
}
#define CHECK_EQ(got, want) check_eq(uint64_t(got), uint64_t(want), #got, __LINE__)
#define CHECK(cond) check_eq(uint64_t(bool(cond)), 1, #cond, __LINE__)

// ------------------------------------------------------------------------------------------
// Platform helpers
// ------------------------------------------------------------------------------------------
constexpr uint64_t kRam   = CSDMA_VEC_RAM_BASE;
constexpr uint64_t kFault = CSDMA_VEC_FAULT_BASE;
constexpr unsigned kTDec  = CSDMA_T_DEC;

struct Lat {
  unsigned rd = 2, wr = 2;
};

struct Desc {
  uint64_t src = 0, dst = 0;
  uint32_t len = 0, flags = 0;
  uint64_t next = 0;
};
constexpr uint32_t F_LAST = CSDMA_DESC_F_LAST;
constexpr uint32_t F_IRQ  = CSDMA_DESC_F_IRQ;

uint32_t chreg(int ch, uint32_t r) { return CSDMA_CH_REG(ch, r); }

void put_desc(CsdmaSim& s, uint64_t at, const Desc& d) {
  uint8_t b[32];
  std::memcpy(b + 0x00, &d.src, 8);
  std::memcpy(b + 0x08, &d.dst, 8);
  std::memcpy(b + 0x10, &d.len, 4);
  std::memcpy(b + 0x14, &d.flags, 4);
  std::memcpy(b + 0x18, &d.next, 8);
  s.mem().poke(at, b, 32);
}

void fill(CsdmaSim& s, uint64_t addr, size_t len, uint32_t seed) {
  std::vector<uint8_t> d(len);
  uint32_t st = seed ? seed : 1;
  for (auto& b : d) {
    st ^= st << 13;
    st ^= st >> 17;
    st ^= st << 5;
    b = uint8_t(st);
  }
  s.mem().poke(addr, d.data(), len);
}

void fill_byte(CsdmaSim& s, uint64_t addr, size_t len, uint8_t v) {
  std::vector<uint8_t> d(len, v);
  s.mem().poke(addr, d.data(), len);
}

std::vector<uint8_t> get(CsdmaSim& s, uint64_t addr, size_t len) {
  std::vector<uint8_t> d(len);
  s.mem().peek(addr, d.data(), len);
  return d;
}

// Reference chunking of spec 4.1: the byte count of every chunk of one descriptor.
std::vector<unsigned> ref_chunks(uint64_t s, uint64_t d, uint32_t len, unsigned burst) {
  std::vector<unsigned> out;
  const uint64_t B = 8u << std::min(burst, 4u);
  uint64_t rem = len;
  while (rem) {
    uint64_t n = std::min({B, rem, 4096 - (s % 4096), 4096 - (d % 4096)});
    out.push_back(unsigned(n));
    s += n;
    d += n;
    rem -= n;
  }
  return out;
}

unsigned beats(unsigned n) { return (n + 7) / 8; }

// Reference timing of spec 5.1 for one descriptor.
uint64_t ref_t_desc(Lat l, uint64_t s, uint64_t d, uint32_t len, unsigned burst) {
  uint64_t t = (l.rd + CSDMA_FETCH_BEATS) + kTDec;
  for (unsigned n : ref_chunks(s, d, len, burst)) t += l.rd + l.wr + 2 * beats(n);
  return t;
}

// A simulation with irq-rise recording per channel.
struct Bench {
  CsdmaSim                sim;
  std::array<uint64_t, 4> rise{};
  std::array<uint64_t, 4> fall{};
  std::array<int, 4>      n_rise{};

  static CsdmaSim::Config cfg(Lat l) {
    CsdmaSim::Config c;
    c.lat_rd = l.rd;
    c.lat_wr = l.wr;
    if (!g_trace_dir.empty()) c.trace_path = g_trace_dir + "/" + g_test_name + ".fst";
    return c;
  }
  explicit Bench(Lat l = {}) : sim(cfg(l)) {
    sim.on_irq = [this](int ch, int level, uint64_t cyc) {
      if (level) {
        rise[ch] = cyc;
        ++n_rise[ch];
      } else {
        fall[ch] = cyc;
      }
    };
  }

  // Program the head pointer and START. Returns the edge that accepted the START write.
  uint64_t start(int ch, uint64_t head, unsigned burst = 4, uint32_t extra_ctrl = 0) {
    sim.write(chreg(ch, CSDMA_CH_DESC_LO), uint32_t(head));
    sim.write(chreg(ch, CSDMA_CH_DESC_HI), uint32_t(head >> 32));
    return sim.write(chreg(ch, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START |
                                                   (burst << CSDMA_CH_CTRL_BURST_SHIFT) | extra_ctrl);
  }

  // Tick until channel `ch`'s irq line is high. Returns the edge it rose on.
  uint64_t wait_irq(int ch, uint64_t limit = 2000000) {
    for (uint64_t i = 0; !(sim.irq() & (1u << ch)); ++i) {
      if (i == limit) {
        std::printf("    timeout waiting for irq %d\n", ch);
        g_test_failed = true;
        ++g_failed_checks;
        return 0;
      }
      sim.tick();
    }
    return rise[ch];
  }

  // Poll CH_STATUS through the bus until BUSY clears.
  uint32_t wait_idle(int ch, uint64_t limit = 200000) {
    for (uint64_t i = 0; i < limit; ++i) {
      uint32_t st = sim.read(chreg(ch, CSDMA_CH_STATUS));
      if (!(st & CSDMA_CH_STATUS_BUSY)) return st;
      sim.tick(20);
    }
    std::printf("    timeout waiting for channel %d to go idle\n", ch);
    g_test_failed = true;
    ++g_failed_checks;
    return 0;
  }

  uint32_t rd(uint32_t off) { return sim.read(off); }
  void     wr(uint32_t off, uint32_t v) { sim.write(off, v); }
};

uint32_t status_done() { return CSDMA_CH_STATUS_DONE; }
uint32_t status_err(uint32_t code) {
  return CSDMA_CH_STATUS_ERROR | (code << CSDMA_CH_STATUS_ERR_SHIFT);
}

// ------------------------------------------------------------------------------------------
// Timing table
// ------------------------------------------------------------------------------------------
struct TimingRow {
  std::string case_name;
  Lat         lat;
  uint64_t    formula;
  uint64_t    measured;
};
std::vector<TimingRow> g_timing;

void record_timing(const std::string& name, Lat l, uint64_t formula, uint64_t measured) {
  g_timing.push_back({name, l, formula, measured});
  check_eq(measured, formula, ("event time of '" + name + "'").c_str(), __LINE__);
}

// Run one descriptor with DONE/ERR interrupts enabled and return the event time in cycles.
uint64_t run_one(Bench& b, int ch, uint64_t head, unsigned burst = 4, uint32_t extra = 0) {
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(ch) | CSDMA_IRQ_ERR(ch));
  const uint64_t t0 = b.start(ch, head, burst, extra);
  return b.wait_irq(ch) - t0;
}

// ==========================================================================================
// Tests
// ==========================================================================================

void test_reset_values() {
  Bench b;
  CHECK_EQ(b.rd(CSDMA_ID), CSDMA_ID_VALUE);
  CHECK_EQ(b.rd(CSDMA_VERSION), CSDMA_VERSION_VALUE);
  CHECK_EQ(b.rd(CSDMA_CAPS), CSDMA_CAPS_VALUE);
  for (uint32_t off : {CSDMA_SOFT_RESET, CSDMA_IRQ_STATUS, CSDMA_IRQ_MASK, CSDMA_PERF_CYCLES_LO,
                       CSDMA_PERF_CYCLES_HI, CSDMA_PERF_BYTES_LO, CSDMA_PERF_BYTES_HI})
    CHECK_EQ(b.rd(off), 0);
  for (int ch = 0; ch < 4; ++ch)
    for (uint32_t r = 0; r < CSDMA_CH_STRIDE; r += 4) CHECK_EQ(b.rd(chreg(ch, r)), 0);
  // Unlisted offsets are RAZ.
  for (uint32_t off : {0x018u, 0x01Cu, 0x030u, 0x0FCu, 0x200u, 0x7F0u, 0xFFCu}) CHECK_EQ(b.rd(off), 0);
  CHECK_EQ(b.sim.irq(), 0);
}

void test_register_access() {
  Bench b;
  // CH_CTRL: only ENABLE, DESC_IRQ_ALL and BURST read back; ABORT while idle is ignored.
  b.wr(chreg(1, CSDMA_CH_CTRL), 0xFFFFFFFDu);   // everything except START
  CHECK_EQ(b.rd(chreg(1, CSDMA_CH_CTRL)), CSDMA_CH_CTRL_RW_MASK);
  CHECK_EQ(b.rd(chreg(1, CSDMA_CH_STATUS)), 0);
  // BURST values 5..7 are stored as written.
  b.wr(chreg(1, CSDMA_CH_CTRL), 6u << CSDMA_CH_CTRL_BURST_SHIFT);
  CHECK_EQ(b.rd(chreg(1, CSDMA_CH_CTRL)), 6u << CSDMA_CH_CTRL_BURST_SHIFT);
  // Head pointer: DESC_HI keeps only ADDR_BITS-32 bits.
  b.wr(chreg(2, CSDMA_CH_DESC_LO), 0xFFFFFFFFu);
  b.wr(chreg(2, CSDMA_CH_DESC_HI), 0xFFFFFFFFu);
  CHECK_EQ(b.rd(chreg(2, CSDMA_CH_DESC_LO)), 0xFFFFFFFFu);
  CHECK_EQ(b.rd(chreg(2, CSDMA_CH_DESC_HI)), CSDMA_CH_DESC_HI_MASK);
  // IRQ_MASK keeps only the defined bits; IRQ_STATUS W1C of clear bits does nothing.
  b.wr(CSDMA_IRQ_MASK, 0xFFFFFFFFu);
  CHECK_EQ(b.rd(CSDMA_IRQ_MASK), CSDMA_IRQ_VALID_MASK);
  b.wr(CSDMA_IRQ_STATUS, 0xFFFFFFFFu);
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), 0);
  // Read-only registers ignore writes.
  for (uint32_t off : {CSDMA_ID, CSDMA_VERSION, CSDMA_CAPS, CSDMA_PERF_CYCLES_LO, CSDMA_PERF_BYTES_HI})
    b.wr(off, 0x12345678u);
  CHECK_EQ(b.rd(CSDMA_ID), CSDMA_ID_VALUE);
  CHECK_EQ(b.rd(CSDMA_CAPS), CSDMA_CAPS_VALUE);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), 0);
  b.wr(chreg(0, CSDMA_CH_STATUS), 0xFFFFFFFFu);
  b.wr(chreg(0, CSDMA_CH_BYTES_DONE), 0xFFFFFFFFu);
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), 0);
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 0);
  // Sub-word and misaligned accesses: SLVERR, no effect.
  b.sim.write(CSDMA_IRQ_MASK, 0, 0x3);
  b.sim.tick();
  CHECK_EQ(b.sim.last_bresp(), 2);
  CHECK_EQ(b.rd(CSDMA_IRQ_MASK), CSDMA_IRQ_VALID_MASK);
  b.sim.write(CSDMA_IRQ_MASK + 1, 0);
  b.sim.tick();
  CHECK_EQ(b.sim.last_bresp(), 2);
  CHECK_EQ(b.rd(CSDMA_IRQ_MASK), CSDMA_IRQ_VALID_MASK);
  bool err = false;
  b.sim.read(CSDMA_ID + 2, nullptr, &err);
  CHECK(err);
  b.sim.write(CSDMA_IRQ_MASK, 0);
  b.sim.tick();
  CHECK_EQ(b.sim.last_bresp(), 0);
  // START without ENABLE (after this write) is ignored.
  put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 64, F_LAST, 0});
  b.wr(chreg(3, CSDMA_CH_DESC_LO), uint32_t(kRam));
  b.wr(chreg(3, CSDMA_CH_CTRL), CSDMA_CH_CTRL_START);
  b.sim.tick(200);
  CHECK_EQ(b.rd(chreg(3, CSDMA_CH_STATUS)), 0);
  CHECK_EQ(b.rd(chreg(3, CSDMA_CH_BYTES_DONE)), 0);
  // ENABLE and START in one write: honoured.
  b.wr(chreg(3, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START);
  CHECK_EQ(b.wait_idle(3), status_done());
  CHECK_EQ(b.rd(chreg(3, CSDMA_CH_BYTES_DONE)), 64);
}

void test_single_transfer() {
  struct Case {
    const char* name;
    Lat         lat;
    uint64_t    src_off, dst_off;
    uint32_t    len;
    unsigned    burst;
  };
  const Case cases[] = {
      {"1 desc, 8 B", {2, 2}, 0x1000, 0x9000, 8, 4},
      {"1 desc, 13 B (partial last beat)", {2, 2}, 0x1000, 0x9000, 13, 4},
      {"1 desc, 128 B, BURST=4", {2, 2}, 0x1000, 0x9000, 128, 4},
      {"1 desc, 4096 B, BURST=4 (32 chunks)", {2, 2}, 0x1000, 0x9000, 4096, 4},
      {"1 desc, 4096 B, BURST=0 (512 chunks)", {2, 2}, 0x1000, 0x9000, 4096, 0},
      {"1 desc, 1000 B, 4 KiB splits", {2, 2}, 0x1FF0, 0x9F88, 1000, 4},
      {"1 desc, 256 B, LAT 1/1", {1, 1}, 0x1000, 0x9000, 256, 4},
      {"1 desc, 256 B, LAT 3/5", {3, 5}, 0x1000, 0x9000, 256, 4},
      {"1 desc, 256 B, LAT 8/2", {8, 2}, 0x1000, 0x9000, 256, 2},
      {"1 desc, 300 B, LAT 4/4, BURST=3", {4, 4}, 0x1000, 0x9000, 300, 3},
  };
  for (const Case& c : cases) {
    Bench b(c.lat);
    const uint64_t head = kRam + 0x100000, src = kRam + c.src_off, dst = kRam + c.dst_off;
    fill(b.sim, src, c.len, 7);
    fill_byte(b.sim, dst, c.len + 16, 0xAA);
    put_desc(b.sim, head, {src, dst, c.len, F_LAST | F_IRQ, 0});
    const uint64_t t = run_one(b, 0, head, c.burst);
    record_timing(c.name, c.lat, ref_t_desc(c.lat, src, dst, c.len, c.burst), t);
    CHECK(get(b.sim, dst, c.len) == get(b.sim, src, c.len));
    CHECK(get(b.sim, dst + c.len, 16) == std::vector<uint8_t>(16, 0xAA));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), c.len);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 1);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_CUR_DESC_LO)), uint32_t(head));
    // DESC (IRQ flag) and DONE are set at the same instant.
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0) | CSDMA_IRQ_DESC(0));
    CHECK_EQ(b.n_rise[0], 1);
  }
}

void test_chain() {
  for (bool irq_all : {false, true}) {
    Lat  l;
    Bench b(l);
    const uint64_t d0 = kRam + 0x200000, d1 = kRam + 0x200040, d2 = kRam + 0x2000a0;
    const Desc descs[3] = {
        {kRam + 0x10000, kRam + 0x20000, 200, 0, d1},
        {kRam + 0x11000, kRam + 0x21000, 4100, F_IRQ, d2},
        {kRam + 0x13000, kRam + 0x23000, 77, F_LAST, 0xdeadbeef00ull /* ignored: LAST */},
    };
    uint64_t want = 0, bytes = 0;
    const uint64_t at[3] = {d0, d1, d2};
    for (int i = 0; i < 3; ++i) {
      fill(b.sim, descs[i].src, descs[i].len, 100 + i);
      put_desc(b.sim, at[i], descs[i]);
      want += ref_t_desc(l, descs[i].src, descs[i].dst, descs[i].len, 4);
      bytes += descs[i].len;
    }
    b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));
    const uint64_t t0 = b.start(0, d0, 4, irq_all ? CSDMA_CH_CTRL_DESC_IRQ_ALL : 0);
    const uint64_t t  = b.wait_irq(0) - t0;
    record_timing(irq_all ? "3-desc chain, DESC_IRQ_ALL" : "3-desc chain (200 B, 4100 B, 77 B)", l,
                  want, t);
    for (int i = 0; i < 3; ++i) CHECK(get(b.sim, descs[i].dst, descs[i].len) == get(b.sim, descs[i].src, descs[i].len));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 3);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), bytes);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_CUR_DESC_LO)), uint32_t(d2));
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0) | CSDMA_IRQ_DESC(0));
  }
  // DESC bit comes from the descriptor flag, not from LAST: a chain without IRQ flags and
  // without DESC_IRQ_ALL sets only DONE.
  Bench b;
  put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 16, 0, kRam + 0x20});
  put_desc(b.sim, kRam + 0x20, {kRam + 0x1000, kRam + 0x3000, 16, F_LAST, 0});
  run_one(b, 0, kRam);
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 2);
}

void test_desc_irq_timing() {
  // DESC[n] rises when a non-final descriptor with the IRQ flag completes.
  Lat l;
  Bench b(l);
  const Desc d0{kRam + 0x1000, kRam + 0x5000, 256, F_IRQ, kRam + 0x40};
  const Desc d1{kRam + 0x2000, kRam + 0x6000, 64, F_LAST, 0};
  put_desc(b.sim, kRam, d0);
  put_desc(b.sim, kRam + 0x40, d1);
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DESC(0));
  const uint64_t t0 = b.start(0, kRam);
  const uint64_t t  = b.wait_irq(0) - t0;
  record_timing("DESC irq of descriptor 0 of 2", l, ref_t_desc(l, d0.src, d0.dst, d0.len, 4), t);
  b.wait_idle(0);
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0) | CSDMA_IRQ_DESC(0));
}

void test_errors() {
  Lat l;
  const uint64_t fetch = l.rd + CSDMA_FETCH_BEATS;
  const uint64_t dec   = fetch + kTDec;

  {  // DESC_ALIGN on the head pointer: fails at the START instant, never BUSY.
    Bench b(l);
    const uint64_t t = run_one(b, 1, kRam + 0x10);
    record_timing("DESC_ALIGN (head)", l, 0, t);
    CHECK_EQ(b.rd(chreg(1, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DESC_ALIGN));
    CHECK_EQ(b.rd(chreg(1, CSDMA_CH_CUR_DESC_LO)), uint32_t(kRam + 0x10));
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(1));
    CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), 0);
  }
  {  // DESC_ALIGN on `next`: at the instant the second fetch would begin.
    Bench b(l);
    const Desc d{kRam + 0x1000, kRam + 0x2000, 40, 0, kRam + 0x48};
    put_desc(b.sim, kRam, d);
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("DESC_ALIGN (next)", l, ref_t_desc(l, d.src, d.dst, d.len, 4), t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DESC_ALIGN));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_CUR_DESC_LO)), uint32_t(kRam + 0x48));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 1);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 40);
  }
  {  // DESC_BUSERR: head in the fault window.
    Bench b(l);
    const uint64_t t = run_one(b, 2, kFault + 0x100);
    record_timing("DESC_BUSERR", l, fetch, t);
    CHECK_EQ(b.rd(chreg(2, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DESC_BUSERR));
    CHECK_EQ(b.rd(chreg(2, CSDMA_CH_CUR_DESC_LO)), uint32_t(kFault + 0x100));
  }
  {  // DESC_BUSERR: `next` with address bits above 40 (travels as ARUSER, answered DECERR).
    Bench b(l);
    b.sim.record_bus = true;
    const uint64_t bad = (1ull << 40) | kRam;   // low 40 bits are valid RAM
    const Desc d{kRam + 0x1000, kRam + 0x2000, 8, 0, bad};
    put_desc(b.sim, kRam, d);
    put_desc(b.sim, kRam + 0x40, d);
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("DESC_BUSERR (next above 40 bits)", l,
                  ref_t_desc(l, d.src, d.dst, d.len, 4) + fetch, t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DESC_BUSERR));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_CUR_DESC_HI)), 0x100);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_CUR_DESC_LO)), uint32_t(kRam));
    CHECK(b.sim.bursts.back().user);
  }
  {  // ZERO_LEN, and ZERO_LEN wins over ADDR_ALIGN.
    for (bool also_misaligned : {false, true}) {
      Bench b(l);
      put_desc(b.sim, kRam, {kRam + 0x1000 + (also_misaligned ? 3 : 0), kRam + 0x2000, 0, F_LAST, 0});
      const uint64_t t = run_one(b, 0, kRam);
      record_timing(also_misaligned ? "ZERO_LEN (also misaligned)" : "ZERO_LEN", l, dec, t);
      CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_ZERO_LEN));
    }
  }
  {  // ADDR_ALIGN on src and on dst.
    for (int which = 0; which < 2; ++which) {
      Bench b(l);
      put_desc(b.sim, kRam, {kRam + 0x1000 + (which == 0 ? 4 : 0),
                             kRam + 0x2000 + (which == 1 ? 1 : 0), 64, F_LAST, 0});
      const uint64_t t = run_one(b, 0, kRam);
      record_timing(which == 0 ? "ADDR_ALIGN (src)" : "ADDR_ALIGN (dst)", l, dec, t);
      CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_ADDR_ALIGN));
      CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 0);
    }
  }
  {  // SRC_BUSERR on the first chunk.
    Bench b(l);
    const uint64_t dst = kRam + 0x2000;
    fill_byte(b.sim, dst, 256, 0x55);
    put_desc(b.sim, kRam, {kFault, dst, 256, F_LAST, 0});
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("SRC_BUSERR (chunk 1)", l, dec + l.rd + 16, t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_SRC_BUSERR));
    CHECK(get(b.sim, dst, 256) == std::vector<uint8_t>(256, 0x55));
  }
  {  // SRC_BUSERR on the third chunk: the source runs off the end of RAM.
    Bench b(l);
    const uint64_t src = kRam + AxiMem::kRamSize - 256, dst = kRam + 0x2000;
    fill(b.sim, src, 256, 9);
    fill_byte(b.sim, dst, 512, 0x55);
    put_desc(b.sim, kRam, {src, dst, 512, F_LAST, 0});
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("SRC_BUSERR (chunk 3)", l, dec + 2 * (l.rd + l.wr + 32) + l.rd + 16, t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_SRC_BUSERR));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 256);
    CHECK(get(b.sim, dst, 256) == get(b.sim, src, 256));                 // earlier chunks stay
    CHECK(get(b.sim, dst + 256, 256) == std::vector<uint8_t>(256, 0x55));  // nothing after
  }
  {  // DST_BUSERR on the first chunk.
    Bench b(l);
    put_desc(b.sim, kRam, {kRam + 0x1000, kFault + 0x40, 100, F_LAST, 0});
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("DST_BUSERR (chunk 1)", l, dec + l.rd + l.wr + 2 * 13, t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DST_BUSERR));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 0);
  }
  {  // DST_BUSERR on chunk 2 with dst bits above 40: the RAM alias must stay untouched.
    Bench b(l);
    b.sim.record_bus = true;
    const uint64_t alias = kRam + 0x3000 - 128;
    const uint64_t dst   = (1ull << 40) | alias;
    fill(b.sim, kRam + 0x1000, 256, 3);
    fill(b.sim, kRam + 0x5000, 256, 4);   // what a wrong write through the alias would leave
    fill_byte(b.sim, alias, 256, 0x66);
    put_desc(b.sim, kRam, {kRam + 0x1000, alias, 256, 0, kRam + 0x20});
    put_desc(b.sim, kRam + 0x20, {kRam + 0x5000, dst, 256, F_LAST, 0});
    const uint64_t t = run_one(b, 0, kRam);
    record_timing("DST_BUSERR (dst above 40 bits)", l,
                  ref_t_desc(l, kRam + 0x1000, alias, 256, 4) + dec + l.rd + l.wr + 32, t);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_DST_BUSERR));
    CHECK(get(b.sim, alias, 256) == get(b.sim, kRam + 0x1000, 256));  // desc 0 wrote it once
    CHECK(b.sim.bursts.back().write && b.sim.bursts.back().user);
  }
  {  // CHAIN_LEN: a descriptor that points at itself, 256 completions then the 257th fetch.
    Bench b(l);
    const Desc d{kRam + 0x1000, kRam + 0x2000, 8, 0, kRam + 0x400};
    put_desc(b.sim, kRam + 0x400, d);
    const uint64_t t = run_one(b, 3, kRam + 0x400);
    record_timing("CHAIN_LEN (self loop)", l, 256 * ref_t_desc(l, d.src, d.dst, d.len, 4), t);
    CHECK_EQ(b.rd(chreg(3, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_CHAIN_LEN));
    CHECK_EQ(b.rd(chreg(3, CSDMA_CH_DESC_COUNT)), 256);
    CHECK_EQ(b.rd(chreg(3, CSDMA_CH_BYTES_DONE)), 256 * 8);
    CHECK_EQ(b.rd(chreg(3, CSDMA_CH_CUR_DESC_LO)), uint32_t(kRam + 0x400));
  }
  {  // A chain of exactly 256 descriptors is legal.
    Bench b(l);
    for (int i = 0; i < 256; ++i)
      put_desc(b.sim, kRam + 0x10000 + 32 * i,
               {kRam + 0x1000, kRam + 0x2000, 8, i == 255 ? F_LAST : 0, kRam + 0x10000 + 32 * (i + 1)});
    run_one(b, 0, kRam + 0x10000);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 256);
  }
}

void test_abort() {
  Lat l;
  const uint64_t dec     = l.rd + CSDMA_FETCH_BEATS + kTDec;
  const uint64_t t_chunk = l.rd + l.wr + 2 * 16;   // 128-byte chunks
  // Abort on a chunk-completion edge (the chunk counts) and one edge earlier (it does not).
  for (int early = 0; early < 2; ++early) {
    Bench b(l);
    b.sim.record_bus = true;
    const uint32_t len = 64 * 1024;
    fill(b.sim, kRam + 0x100000, len, 5);
    put_desc(b.sim, kRam, {kRam + 0x100000, kRam + 0x200000, len, F_LAST, 0});
    b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0));
    const uint64_t t0     = b.start(0, kRam);
    const uint64_t k      = 10;
    const uint64_t target = t0 + dec + k * t_chunk - uint64_t(early);
    b.sim.tick(target - 1 - b.sim.cycle());
    const uint64_t ta = b.sim.write(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT);
    CHECK_EQ(ta, target);
    CHECK_EQ(b.wait_irq(0), ta);   // ERR rises on the ABORT edge
    record_timing(early ? "ABORTED (1 edge before chunk 10 completes)" : "ABORTED (on chunk 10 completion edge)",
                  l, 0, b.rise[0] - ta);
    const uint32_t want_bytes = uint32_t((early ? k - 1 : k) * 128);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_err(CSDMA_ERR_ABORTED));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), want_bytes);
    CHECK_EQ(b.rd(CSDMA_PERF_BYTES_LO), want_bytes);
    CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), ta - t0);
    CHECK(get(b.sim, kRam + 0x200000, want_bytes) == get(b.sim, kRam + 0x100000, want_bytes));
    // The next chunk was never issued: the last write burst on the bus is chunk k (or k-1).
    b.sim.tick(100);
    uint64_t writes = 0;
    for (const auto& br : b.sim.bursts) writes += br.write;
    CHECK_EQ(writes, k);   // early: chunk k's write burst was already in flight (orphaned)
  }
  {  // Abort in the middle of a write burst: the remaining beats go out with WSTRB = 0.
    Bench b(l);
    b.sim.record_bus = true;
    fill(b.sim, kRam + 0x100000, 4096, 6);
    fill_byte(b.sim, kRam + 0x200000, 4096, 0x77);
    put_desc(b.sim, kRam, {kRam + 0x100000, kRam + 0x200000, 4096, F_LAST, 0});
    const uint64_t t0 = b.start(0, kRam);
    // Chunk 0 write: AW + beat 0 on edge t0+dec+(rd+16)+1, beats on the following edges.
    const uint64_t w0     = t0 + dec + l.rd + 16 + 1;
    const uint64_t target = w0 + 5;   // beats 0..5 accepted with strobes, 6..15 after abort
    b.sim.tick(target - 1 - b.sim.cycle());
    b.sim.write(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT);
    b.sim.tick(50);
    unsigned zero = 0, full = 0;
    for (const auto& wb : b.sim.wbeats) (wb.strb == 0 ? zero : full) += 1;
    CHECK_EQ(full, 6);
    CHECK_EQ(zero, 10);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 0);
    // A START right away waits for the orphaned burst to drain, then runs normally.
    put_desc(b.sim, kRam + 0x40, {kRam + 0x100000, kRam + 0x300000, 1000, F_LAST, 0});
    b.start(0, kRam + 0x40);
    CHECK_EQ(b.wait_idle(0), status_done());
    CHECK(get(b.sim, kRam + 0x300000, 1000) == get(b.sim, kRam + 0x100000, 1000));
  }
  {  // ABORT on the edge where the chain completes: the completion wins, ABORT is ignored.
    Bench b(l);
    put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 256, F_LAST, 0});
    const uint64_t T  = ref_t_desc(l, kRam + 0x1000, kRam + 0x2000, 256, 4);
    const uint64_t t0 = b.start(0, kRam);
    b.sim.tick(t0 + T - 1 - b.sim.cycle());
    const uint64_t ta = b.sim.write(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT);
    CHECK_EQ(ta, t0 + T);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 256);
  }
  {  // ABORT while idle is ignored; ABORT+START in one write restarts a busy channel.
    Bench b(l);
    put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 32, F_LAST, 0});
    b.start(0, kRam);
    CHECK_EQ(b.wait_idle(0), status_done());
    b.wr(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(0));

    put_desc(b.sim, kRam + 0x20, {kRam + 0x10000, kRam + 0x20000, 8192, F_LAST, 0});
    b.wr(CSDMA_IRQ_STATUS, CSDMA_IRQ_VALID_MASK);
    b.start(0, kRam + 0x20);
    b.sim.tick(300);
    b.wr(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_ABORT | CSDMA_CH_CTRL_START);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_STATUS)), CSDMA_CH_STATUS_BUSY);
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(0));   // the abort raised ERR
    CHECK_EQ(b.wait_idle(0), status_done());
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 8192);
    CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_ERR(0) | CSDMA_IRQ_DONE(0));
  }
}

void test_w1c_and_masking() {
  Bench b;
  put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 64, F_LAST | F_IRQ, 0});
  b.start(2, kRam);
  CHECK_EQ(b.wait_idle(2), status_done());
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
  CHECK_EQ(b.sim.irq(), 0);                                   // all masked
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(1) | CSDMA_IRQ_ERR(2));  // other bits of the group
  CHECK_EQ(b.sim.irq(), 0);
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DESC(2));
  CHECK_EQ(b.sim.irq(), 1u << 2);                              // only line 2
  b.wr(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(2));                   // W1C of an unmasked bit
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DESC(2));
  CHECK_EQ(b.sim.irq(), 1u << 2);
  b.wr(CSDMA_IRQ_STATUS, 0);                                   // writing 0 clears nothing
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DESC(2));
  const uint64_t tc = b.sim.write(CSDMA_IRQ_STATUS, CSDMA_IRQ_DESC(2));
  CHECK_EQ(b.sim.irq(), 0);
  CHECK_EQ(b.fall[2], tc);                                     // line drops on the W1C edge
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), 0);
  // Status survives masking: unmasking after the fact raises the line.
  b.wr(CSDMA_IRQ_MASK, 0);
  b.start(2, kRam);
  b.wait_idle(2);
  CHECK_EQ(b.sim.irq(), 0);
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(2));
  CHECK_EQ(b.sim.irq(), 1u << 2);

  // A W1C landing on the same edge as a hardware set of that bit: the set wins.
  Lat l;
  const uint64_t T = ref_t_desc(l, kRam + 0x1000, kRam + 0x2000, 64, 4);
  const uint64_t t0 = b.start(2, kRam);   // DONE(2) is still set from the previous run
  b.sim.tick(t0 + T - 1 - b.sim.cycle());
  const uint64_t tw = b.sim.write(CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
  CHECK_EQ(tw, t0 + T);
  CHECK_EQ(b.rd(CSDMA_IRQ_STATUS), CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
  CHECK_EQ(b.sim.irq(), 1u << 2);
}

// Data bursts on the bus (fetches are 4-beat reads of descriptor addresses, filtered out).
std::vector<CsdmaSim::Burst> data_bursts(const CsdmaSim& s, uint64_t desc_lo, uint64_t desc_hi) {
  std::vector<CsdmaSim::Burst> v;
  for (const auto& br : s.bursts)
    if (br.write || br.addr < desc_lo || br.addr >= desc_hi) v.push_back(br);
  return v;
}

void test_chunking_4k() {
  struct Case {
    uint64_t src, dst;
    uint32_t len;
    unsigned burst;
  };
  const Case cases[] = {
      {kRam + 0x0FF0, kRam + 0x12F88, 600, 4},
      {kRam + 0x1F80, kRam + 0x4FF8, 4000, 4},
      {kRam + 0x3FF8, kRam + 0x7000, 300, 2},
      {kRam + 0x8FC0, kRam + 0xAFD0, 129, 7},
  };
  for (const Case& c : cases) {
    Bench b;
    b.sim.record_bus = true;
    fill(b.sim, c.src, c.len, 11);
    put_desc(b.sim, kRam + 0x800000, {c.src, c.dst, c.len, F_LAST, 0});
    run_one(b, 0, kRam + 0x800000, c.burst);
    CHECK(get(b.sim, c.dst, c.len) == get(b.sim, c.src, c.len));
    const auto bursts = data_bursts(b.sim, kRam + 0x800000, kRam + 0x800020);
    const auto chunks = ref_chunks(c.src, c.dst, c.len, c.burst);
    CHECK_EQ(bursts.size(), 2 * chunks.size());
    uint64_t s = c.src, d = c.dst;
    for (size_t i = 0; i < chunks.size() && 2 * i + 1 < bursts.size(); ++i) {
      const auto& r = bursts[2 * i];
      const auto& w = bursts[2 * i + 1];
      CHECK(!r.write && w.write);
      CHECK_EQ(r.addr, s);
      CHECK_EQ(w.addr, d);
      CHECK_EQ(r.beats, beats(chunks[i]));
      CHECK_EQ(w.beats, beats(chunks[i]));
      CHECK((r.addr % 4096) + 8 * r.beats <= 4096);
      CHECK((w.addr % 4096) + 8 * w.beats <= 4096);
      s += chunks[i];
      d += chunks[i];
    }
  }
}

void test_burst_sizes() {
  for (unsigned burst = 0; burst < 8; ++burst) {
    Bench b;
    b.sim.record_bus = true;
    fill(b.sim, kRam + 0x10000, 512, burst + 1);
    put_desc(b.sim, kRam, {kRam + 0x10000, kRam + 0x20000, 512, F_LAST, 0});
    run_one(b, 0, kRam, burst);
    CHECK(get(b.sim, kRam + 0x20000, 512) == get(b.sim, kRam + 0x10000, 512));
    const unsigned want = 1u << std::min(burst, 4u);
    const auto bursts = data_bursts(b.sim, kRam, kRam + 0x20);
    CHECK_EQ(bursts.size(), 2 * (64 / want));
    for (const auto& br : bursts) CHECK_EQ(br.beats, want);
  }
  {  // BURST is sampled at each descriptor fetch: a change mid-chain applies to the next one.
    Bench b;
    b.sim.record_bus = true;
    put_desc(b.sim, kRam, {kRam + 0x10000, kRam + 0x20000, 4096, 0, kRam + 0x20});
    put_desc(b.sim, kRam + 0x20, {kRam + 0x10000, kRam + 0x30000, 256, F_LAST, 0});
    b.start(0, kRam, 4);
    b.sim.tick(50);
    b.wr(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | (1u << CSDMA_CH_CTRL_BURST_SHIFT));
    b.wait_idle(0);
    const auto bursts = data_bursts(b.sim, kRam, kRam + 0x40);
    CHECK_EQ(bursts.size(), 2 * (32 + 16));
    CHECK_EQ(bursts.front().beats, 16);
    CHECK_EQ(bursts.back().beats, 2);
  }
}

void test_partial_last_beat() {
  for (uint32_t len : {1u, 7u, 13u, 63u, 129u}) {
    Bench b;
    b.sim.record_bus = true;
    const uint64_t src = kRam + 0x1000, dst = kRam + 0x2000;
    fill(b.sim, src, 256, len);
    fill_byte(b.sim, dst, 256, 0xAA);
    put_desc(b.sim, kRam, {src, dst, len, F_LAST, 0});
    run_one(b, 0, kRam);
    CHECK(get(b.sim, dst, len) == get(b.sim, src, len));
    CHECK(get(b.sim, dst + len, 256 - len) == std::vector<uint8_t>(256 - len, 0xAA));
    // WSTRB is full on every beat except the last beat of the final chunk.
    const auto& wb = b.sim.wbeats;
    CHECK(!wb.empty());
    for (size_t i = 0; i + 1 < wb.size(); ++i) CHECK_EQ(wb[i].strb, 0xFF);
    CHECK(wb.back().last);
    CHECK_EQ(wb.back().strb, (len % 8) ? (1u << (len % 8)) - 1 : 0xFFu);
    CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), len);
  }
}

void test_overlap_forward() {
  // Overlapping src/dst behave exactly as the forward chunk-by-chunk rule produces.
  for (unsigned burst : {0u, 4u}) {
    Bench b;
    const uint64_t base = kRam + 0x5000;
    const uint64_t src = base, dst = base + 8;
    const uint32_t len = 300;
    fill(b.sim, base, 512, 99);
    std::vector<uint8_t> img = get(b.sim, base, 512);
    uint64_t s = src, d = dst;
    for (unsigned n : ref_chunks(src, dst, len, burst)) {   // reference: read all, then write
      std::vector<uint8_t> tmp(img.begin() + (s - base), img.begin() + (s - base) + n);
      std::copy(tmp.begin(), tmp.end(), img.begin() + (d - base));
      s += n;
      d += n;
    }
    put_desc(b.sim, kRam, {src, dst, len, F_LAST, 0});
    run_one(b, 0, kRam, burst);
    CHECK(get(b.sim, base, 512) == img);
  }
}

void test_perf_counters() {
  Lat l;
  Bench b(l);
  put_desc(b.sim, kRam, {kRam + 0x1000, kRam + 0x2000, 1000, F_LAST, 0});
  put_desc(b.sim, kRam + 0x20, {kRam + 0x1000, kRam + 0x3000, 77, F_LAST, 0});
  put_desc(b.sim, kRam + 0x40, {kFault, kRam + 0x3000, 77, F_LAST, 0});
  const uint64_t t1 = run_one(b, 0, kRam);
  const uint64_t t2 = run_one(b, 1, kRam + 0x20);
  const uint64_t t3 = run_one(b, 2, kRam + 0x40);
  CHECK_EQ(b.rd(CSDMA_PERF_BYTES_LO), 1077);
  CHECK_EQ(b.rd(CSDMA_PERF_BYTES_HI), 0);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), t1 + t2 + t3);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_HI), 0);
  // Two channels busy at once: both busy times are added.
  put_desc(b.sim, kRam + 0x60, {kRam + 0x10000, kRam + 0x20000, 2048, F_LAST, 0});
  put_desc(b.sim, kRam + 0x80, {kRam + 0x30000, kRam + 0x40000, 2048, F_LAST, 0});
  b.wr(CSDMA_IRQ_STATUS, CSDMA_IRQ_VALID_MASK);
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0) | CSDMA_IRQ_DONE(3));
  const uint64_t s0 = b.start(0, kRam + 0x60);
  const uint64_t s3 = b.start(3, kRam + 0x80);
  const uint64_t e0 = b.wait_irq(0);
  const uint64_t e3 = b.wait_irq(3);
  CHECK_EQ(b.rd(CSDMA_PERF_BYTES_LO), 1077 + 4096);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), t1 + t2 + t3 + (e0 - s0) + (e3 - s3));
  // Soft reset clears everything, including the counters.
  b.wr(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
  CHECK_EQ(b.rd(CSDMA_PERF_BYTES_LO), 0);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), 0);
}

// Contention: n channels busy at once. Round-robin order is checked against a reference
// model on every arbitration (CsdmaSim::rr_*); data, counters and bus exclusivity (SVA) too.
void test_contention(int nch) {
  Lat l;
  Bench b(l);
  b.sim.record_bus = true;
  struct Plan {
    uint64_t head;
    std::vector<Desc> descs;
  };
  std::vector<Plan> plans(nch);
  for (int ch = 0; ch < nch; ++ch) {
    const uint64_t region = kRam + 0x1000000ull * (ch + 1);
    plans[ch].head = region;
    const int n = 2 + ch;
    for (int i = 0; i < n; ++i) {
      Desc d{region + 0x10000 + 0x2000 * i, region + 0x80000 + 0x2000 * i, uint32_t(500 + 333 * i + 17 * ch),
             uint32_t(i == n - 1 ? F_LAST : 0), region + 32 * (i + 1)};
      fill(b.sim, d.src, d.len, 1000 + ch * 10 + i);
      put_desc(b.sim, region + 32 * i, d);
      plans[ch].descs.push_back(d);
    }
  }
  uint32_t mask = 0;
  for (int ch = 0; ch < nch; ++ch) mask |= CSDMA_IRQ_DONE(ch) | CSDMA_IRQ_ERR(ch);
  b.wr(CSDMA_IRQ_MASK, mask);
  std::vector<uint64_t> t0(nch), t1(nch);
  for (int ch = 0; ch < nch; ++ch) t0[ch] = b.start(ch, plans[ch].head, unsigned(4 - ch % 3));
  for (int ch = 0; ch < nch; ++ch) t1[ch] = b.wait_irq(ch);

  uint64_t cycles = 0, bytes = 0;
  for (int ch = 0; ch < nch; ++ch) {
    CHECK_EQ(b.rd(chreg(ch, CSDMA_CH_STATUS)), status_done());
    CHECK_EQ(b.rd(chreg(ch, CSDMA_CH_DESC_COUNT)), plans[ch].descs.size());
    for (const Desc& d : plans[ch].descs) {
      CHECK(get(b.sim, d.dst, d.len) == get(b.sim, d.src, d.len));
      bytes += d.len;
    }
    cycles += t1[ch] - t0[ch];
  }
  CHECK_EQ(b.rd(CSDMA_PERF_BYTES_LO), bytes);
  CHECK_EQ(b.rd(CSDMA_PERF_CYCLES_LO), cycles);
  CHECK(b.sim.rr_checks > 0);
  CHECK_EQ(b.sim.rr_errors, 0);
  // Bursts never overlap: each address phase starts after the previous burst ended. (The SVA
  // a_one_burst checks the same on every edge; here we also check that, while all channels
  // were requesting, consecutive grants rotate through every channel.)
  unsigned rotations = 0;
  for (size_t i = 0; i + size_t(nch) <= b.sim.grants.size(); ++i) {
    bool rot = true;
    for (int k = 1; k < nch; ++k) rot = rot && b.sim.grants[i + k] == (b.sim.grants[i] + k) % nch;
    rotations += rot;
  }
  CHECK(rotations > 10);
  // Contention costs time: every channel finished later than it would alone.
  for (int ch = 0; ch < nch; ++ch) {
    uint64_t alone = 0;
    for (const Desc& d : plans[ch].descs) alone += ref_t_desc(l, d.src, d.dst, d.len, 4 - ch % 3);
    CHECK(t1[ch] - t0[ch] > alone);
  }
}

void test_contention_2() { test_contention(2); }
void test_contention_4() { test_contention(4); }

void test_soft_reset() {
  Bench b;
  for (int ch = 0; ch < 2; ++ch) {
    put_desc(b.sim, kRam + 0x40 * ch, {kRam + 0x100000, kRam + 0x200000 + 0x100000 * ch, 32768, F_LAST, 0});
    b.start(ch, kRam + 0x40 * ch);
  }
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
  b.wr(chreg(3, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | (2u << CSDMA_CH_CTRL_BURST_SHIFT));
  put_desc(b.sim, kRam + 0x200, {kRam + 0x100000, kRam + 0x2000, 8, F_LAST, 0});
  b.start(2, kRam + 0x200);
  b.sim.tick(500);
  CHECK(b.sim.irq() & (1u << 2));
  const uint64_t ts = b.sim.write(CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
  CHECK_EQ(b.sim.irq(), 0);
  CHECK_EQ(b.fall[2], ts);
  for (uint32_t off : {CSDMA_IRQ_STATUS, CSDMA_IRQ_MASK, CSDMA_PERF_CYCLES_LO, CSDMA_PERF_BYTES_LO})
    CHECK_EQ(b.rd(off), 0);
  for (int ch = 0; ch < 4; ++ch)
    for (uint32_t r = 0; r < CSDMA_CH_STRIDE; r += 4) CHECK_EQ(b.rd(chreg(ch, r)), 0);
  b.sim.tick(100);   // nothing moves after the reset (in-flight bursts drain, nothing new)
  const size_t n = b.sim.grants.size();
  b.sim.tick(500);
  CHECK_EQ(b.sim.grants.size(), n);
  // The block works normally afterwards.
  fill(b.sim, kRam + 0x100000, 5000, 4);
  put_desc(b.sim, kRam, {kRam + 0x100000, kRam + 0x500000, 5000, F_LAST, 0});
  b.start(1, kRam);
  CHECK_EQ(b.wait_idle(1), status_done());
  CHECK(get(b.sim, kRam + 0x500000, 5000) == get(b.sim, kRam + 0x100000, 5000));
  CHECK_EQ(b.sim.rr_errors, 0);
}

void test_desc_write_while_busy() {
  Bench b;
  put_desc(b.sim, kRam, {kRam + 0x10000, kRam + 0x20000, 8192, F_LAST, 0});
  b.start(0, kRam);
  b.wr(chreg(0, CSDMA_CH_DESC_LO), 0x12345600);
  b.wr(chreg(0, CSDMA_CH_DESC_HI), 0x12);
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_LO)), uint32_t(kRam));
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_HI)), 0);
  // ENABLE cleared while BUSY does not stop the transfer.
  b.wr(chreg(0, CSDMA_CH_CTRL), 0);
  CHECK_EQ(b.wait_idle(0), status_done());
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 8192);
  b.wr(chreg(0, CSDMA_CH_DESC_LO), 0x12345600);
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_LO)), 0x12345600);
  // A second START while BUSY is ignored.
  put_desc(b.sim, kRam + 0x20, {kRam + 0x10000, kRam + 0x30000, 8192, F_LAST, 0});
  b.start(0, kRam + 0x20);
  b.sim.tick(10);
  b.wr(chreg(0, CSDMA_CH_CTRL), CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START);
  CHECK_EQ(b.wait_idle(0), status_done());
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_DESC_COUNT)), 1);
  CHECK_EQ(b.rd(chreg(0, CSDMA_CH_BYTES_DONE)), 8192);
}

// The debug read port (used by chipsim_rtl_vec for zero-time reads while busy) returns
// exactly what an AXI4-Lite read issued in the same cycle returns, for every register.
void test_debug_port_matches_bus() {
  Bench b;
  put_desc(b.sim, kRam, {kRam + 0x10000, kRam + 0x20000, 3000, F_IRQ, kRam + 0x20});
  put_desc(b.sim, kRam + 0x20, {kRam + 0x11000, kRam + 0x21000, 5000, F_LAST, 0});
  put_desc(b.sim, kRam + 0x40, {kRam + 0x30000, kRam + 0x40000, 7000, F_LAST, 0});
  b.wr(CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
  b.start(0, kRam, 3);
  b.start(2, kRam + 0x40, 4);
  std::vector<uint32_t> offs;
  for (uint32_t o = 0; o < 0x40; o += 4) offs.push_back(o);
  for (int ch = 0; ch < 4; ++ch)
    for (uint32_t r = 0; r < CSDMA_CH_STRIDE; r += 4) offs.push_back(chreg(ch, r));
  offs.push_back(0x7F0);
  offs.push_back(CSDMA_ID + 2);   // misaligned: both give 0
  unsigned n = 0;
  for (int round = 0; round < 40; ++round) {
    for (uint32_t off : offs) {
      const uint32_t peek = b.sim.peek_reg(off);
      CHECK_EQ(b.sim.read(off), peek);
      ++n;
    }
    b.sim.tick(37);
  }
  CHECK(n > 1000);
  CHECK_EQ(b.wait_idle(0), status_done());
  CHECK_EQ(b.wait_idle(2), status_done());
}

struct Test {
  const char* name;
  void (*fn)();
};
const Test kTests[] = {
    {"reset_values", test_reset_values},
    {"register_access", test_register_access},
    {"single_transfer", test_single_transfer},
    {"chain", test_chain},
    {"desc_irq_timing", test_desc_irq_timing},
    {"errors", test_errors},
    {"abort", test_abort},
    {"w1c_and_masking", test_w1c_and_masking},
    {"chunking_4k", test_chunking_4k},
    {"burst_sizes", test_burst_sizes},
    {"partial_last_beat", test_partial_last_beat},
    {"overlap_forward", test_overlap_forward},
    {"perf_counters", test_perf_counters},
    {"contention_2ch", test_contention_2},
    {"contention_4ch", test_contention_4},
    {"soft_reset", test_soft_reset},
    {"desc_write_while_busy", test_desc_write_while_busy},
    {"debug_port_matches_bus", test_debug_port_matches_bus},
};

}  // namespace

int main(int argc, char** argv) {
  std::string filter;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--filter" && i + 1 < argc) filter = argv[++i];
    else if (a == "--trace-dir" && i + 1 < argc) g_trace_dir = argv[++i];
    else {
      std::fprintf(stderr, "usage: chipsim_rtl_test [--filter substring] [--trace-dir DIR]\n");
      return 2;
    }
  }
  int passed = 0, failed = 0;
  for (const Test& t : kTests) {
    if (!filter.empty() && std::string(t.name).find(filter) == std::string::npos) continue;
    g_test_name   = t.name;
    g_test_failed = false;
    const int before = g_checks;
    try {
      t.fn();
    } catch (const std::exception& e) {
      std::printf("    exception: %s\n", e.what());
      g_test_failed = true;
    }
    std::printf("%-4s %-24s (%d checks)\n", g_test_failed ? "FAIL" : "ok", t.name, g_checks - before);
    (g_test_failed ? failed : passed) += 1;
  }

  if (!g_timing.empty()) {
    std::printf("\nEvent time vs spec 5.1 (cycles from the START-accept edge; ABORTED: from the ABORT edge)\n");
    std::printf("| %-44s | LAT_RD/WR | spec | RTL | delta |\n", "case");
    std::printf("|%s|-----------|------|-----|-------|\n", std::string(46, '-').c_str());
    for (const auto& r : g_timing)
      std::printf("| %-44s | %u/%u       | %4" PRIu64 " | %4" PRIu64 " | %+5" PRId64 " |\n",
                  r.case_name.c_str(), r.lat.rd, r.lat.wr, r.formula, r.measured,
                  int64_t(r.measured) - int64_t(r.formula));
  }
  std::printf("\n%d tests passed, %d failed; %d checks, %d failed\n", passed, failed, g_checks,
              g_failed_checks);
  return failed ? 1 : 0;
}
