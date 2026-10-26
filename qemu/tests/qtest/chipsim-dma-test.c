/*
 * QTest for the ChipSim DMA engine (chipsim-dma) on the virt machine.
 *
 * Register-level, no guest code: the test plays the CPU through the qtest
 * protocol, owns QEMU_CLOCK_VIRTUAL, and checks every behaviour and every
 * event time of ChipSim docs/REGISTERS.md v1.0 ("spec N.M" below).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "hw/dma/chipsim_dma_regs.h"

#define BASE        CSDMA_VIRT_BASE
#define DEV_PATH    "/machine/chipsim-dma0"
#define RAM         0x40000000ULL
#define RAM_END     (RAM + 128 * 1024 * 1024)
#define FAULT_ADDR  0x80000000ULL       /* unmapped: bus error (spec 8) */
#define DESC_AREA   (RAM + 0x100000)    /* descriptors */
#define SRC_AREA    (RAM + 0x200000)
#define DST_AREA    (RAM + 0x400000)
#define CH_AREA(n)  ((uint64_t)(n) * 0x40000) /* per-channel offset */

#define CYC         CSDMA_CLK_PERIOD_NS
#define LAT_RD      CSDMA_LAT_RD_DEFAULT
#define LAT_WR      CSDMA_LAT_WR_DEFAULT

#define F_LAST      CSDMA_DESC_F_LAST
#define F_IRQ       CSDMA_DESC_F_IRQ
#define C_EN        CSDMA_CH_CTRL_ENABLE
#define C_START     CSDMA_CH_CTRL_START
#define C_ABORT     CSDMA_CH_CTRL_ABORT
#define C_IRQ_ALL   CSDMA_CH_CTRL_DESC_IRQ_ALL
#define C_BURST(b)  ((uint32_t)(b) << CSDMA_CH_CTRL_BURST_SHIFT)
#define ST_BUSY     CSDMA_CH_STATUS_BUSY
#define ST_DONE     CSDMA_CH_STATUS_DONE
#define ST_ERR(c)   (CSDMA_CH_STATUS_ERROR | ((c) << CSDMA_CH_STATUS_ERR_SHIFT))

/* One QEMU instance plus the virtual time the test has advanced it to */
typedef struct Dut {
    QTestState *qts;
    int64_t now;
    uint32_t lat_rd, lat_wr;
} Dut;

static Dut dut_start_args(uint32_t lat_rd, uint32_t lat_wr, const char *extra)
{
    Dut d = { .lat_rd = lat_rd, .lat_wr = lat_wr };

    d.qts = qtest_initf("-machine virt,gic-version=3 -m 128M -display none "
                        "-global chipsim-dma.lat-rd=%u "
                        "-global chipsim-dma.lat-wr=%u %s",
                        lat_rd, lat_wr, extra);
    qtest_irq_intercept_out_named(d.qts, DEV_PATH, "sysbus-irq");
    /* Move off t = 0 so absolute and relative times differ */
    d.now = qtest_clock_step(d.qts, 1000);
    return d;
}

static Dut dut_start(void)
{
    return dut_start_args(LAT_RD, LAT_WR, "");
}

static void dut_stop(Dut *d)
{
    qtest_quit(d->qts);
}

static uint32_t rd(Dut *d, uint32_t off)
{
    return qtest_readl(d->qts, BASE + off);
}

static void wr(Dut *d, uint32_t off, uint32_t val)
{
    qtest_writel(d->qts, BASE + off, val);
}

static uint32_t ch_rd(Dut *d, int ch, uint32_t reg)
{
    return rd(d, CSDMA_CH_REG(ch, reg));
}

static void ch_wr(Dut *d, int ch, uint32_t reg, uint32_t val)
{
    wr(d, CSDMA_CH_REG(ch, reg), val);
}

static bool irq(Dut *d, int ch)
{
    return qtest_get_irq(d->qts, ch);
}

/* The model's next timer wake-up (absolute virtual ns), or -1 */
static int64_t next_event(Dut *d)
{
    QDict *rsp = qtest_qmp(d->qts, "{ 'execute': 'qom-get', 'arguments': "
                           "{ 'path': %s, 'property': 'next-event-ns' } }",
                           DEV_PATH);
    int64_t t = qdict_get_int(rsp, "return");

    qobject_unref(rsp);
    return t;
}

/* Advance virtual time to the absolute instant @t */
static void step_to(Dut *d, int64_t t)
{
    g_assert_cmpint(t, >=, d->now);
    if (t > d->now) {
        d->now = qtest_clock_step(d->qts, t - d->now);
        g_assert_cmpint(d->now, ==, t);
    }
}

static void step(Dut *d, int64_t ns)
{
    step_to(d, d->now + ns);
}

static void put_desc(Dut *d, uint64_t at, uint64_t src, uint64_t dst,
                     uint32_t len, uint32_t flags, uint64_t next)
{
    uint8_t raw[CSDMA_DESC_SIZE];

    stq_le_p(raw + CSDMA_DESC_SRC, src);
    stq_le_p(raw + CSDMA_DESC_DST, dst);
    stl_le_p(raw + CSDMA_DESC_LEN, len);
    stl_le_p(raw + CSDMA_DESC_FLAGS, flags);
    stq_le_p(raw + CSDMA_DESC_NEXT, next);
    qtest_memwrite(d->qts, at, raw, sizeof(raw));
}

static void fill(Dut *d, uint64_t at, size_t len, uint8_t seed)
{
    g_autofree uint8_t *buf = g_malloc(len);

    for (size_t i = 0; i < len; i++) {
        buf[i] = seed + i * 7 + (i >> 8);
    }
    qtest_memwrite(d->qts, at, buf, len);
}

/* dst[0..len) must equal what fill(src, ..., seed) put there */
static void check_copy(Dut *d, uint64_t dst, size_t len, uint8_t seed)
{
    g_autofree uint8_t *buf = g_malloc(len);

    qtest_memread(d->qts, dst, buf, len);
    for (size_t i = 0; i < len; i++) {
        g_assert_cmphex(buf[i], ==, (uint8_t)(seed + i * 7 + (i >> 8)));
    }
}

static void check_untouched(Dut *d, uint64_t at, size_t len)
{
    g_autofree uint8_t *buf = g_malloc(len);

    qtest_memread(d->qts, at, buf, len);
    for (size_t i = 0; i < len; i++) {
        g_assert_cmphex(buf[i], ==, 0);
    }
}

static void start(Dut *d, int ch, uint64_t head, uint32_t ctrl)
{
    ch_wr(d, ch, CSDMA_CH_DESC_LO, head);
    ch_wr(d, ch, CSDMA_CH_DESC_HI, head >> 32);
    ch_wr(d, ch, CSDMA_CH_CTRL, C_EN | C_START | ctrl);
}

/* ---- Reference timing (spec 5.1), computed independently of the model -- */

static int64_t t_fetch(Dut *d)
{
    return (d->lat_rd + CSDMA_FETCH_BEATS) * CYC;
}

static int64_t t_decode(Dut *d)
{
    return t_fetch(d) + CSDMA_T_DEC * CYC;
}

static uint32_t chunk_n(uint64_t s, uint64_t dd, uint32_t rem, int burst)
{
    uint32_t n = 8u << MIN(burst, 4);

    n = MIN(n, rem);
    n = MIN(n, 4096 - (uint32_t)(s % 4096));
    return MIN(n, 4096 - (uint32_t)(dd % 4096));
}

static int64_t t_chunk(Dut *d, uint32_t n)
{
    uint32_t b = DIV_ROUND_UP(n, 8);

    return (d->lat_rd + b + d->lat_wr + b) * CYC;
}

/* T_desc of spec 5.1 */
static int64_t t_desc(Dut *d, uint64_t src, uint64_t dst, uint32_t len,
                      int burst)
{
    int64_t t = t_decode(d);

    for (uint32_t pos = 0; pos < len;) {
        uint32_t n = chunk_n(src + pos, dst + pos, len - pos, burst);

        t += t_chunk(d, n);
        pos += n;
    }
    return t;
}

/*
 * Check that channel @ch leaves BUSY exactly at @t: still busy (and the
 * line still low) 1 ns before, finished with @status at @t.
 */
static void expect_end_at(Dut *d, int ch, int64_t t, uint32_t status)
{
    step_to(d, t - 1);
    g_assert_cmphex(ch_rd(d, ch, CSDMA_CH_STATUS), ==, ST_BUSY);
    g_assert_false(irq(d, ch));
    step_to(d, t);
    g_assert_cmphex(ch_rd(d, ch, CSDMA_CH_STATUS), ==, status);
}

/* ---- Tests ------------------------------------------------------------- */

static void test_reset_values(void)
{
    Dut d = dut_start();

    g_assert_cmphex(rd(&d, CSDMA_ID), ==, 0x43534D44);
    g_assert_cmphex(rd(&d, CSDMA_VERSION), ==, 0x00010000);
    g_assert_cmphex(rd(&d, CSDMA_CAPS), ==, 0x08281004);
    for (uint32_t off = CSDMA_SOFT_RESET; off < 0x100; off += 4) {
        g_assert_cmphex(rd(&d, off), ==, 0);
    }
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        for (uint32_t reg = 0; reg < CSDMA_CH_STRIDE; reg += 4) {
            g_assert_cmphex(ch_rd(&d, ch, reg), ==, 0);
        }
        g_assert_false(irq(&d, ch));
    }
    g_assert_cmpint(next_event(&d), ==, -1);
    dut_stop(&d);
}

static void test_raz_wi(void)
{
    static const uint32_t holes[] = {
        0x018, 0x01C, 0x030, 0x0FC, 0x120, 0x13C, 0x160, 0x200, 0x800,
        0xFFC,
    };
    static const uint32_t ro_global[] = {
        CSDMA_ID, CSDMA_VERSION, CSDMA_CAPS, CSDMA_PERF_CYCLES_LO,
        CSDMA_PERF_CYCLES_HI, CSDMA_PERF_BYTES_LO, CSDMA_PERF_BYTES_HI,
    };
    static const uint32_t ro_ch[] = {
        CSDMA_CH_STATUS, CSDMA_CH_CUR_DESC_LO, CSDMA_CH_CUR_DESC_HI,
        CSDMA_CH_BYTES_DONE, CSDMA_CH_DESC_COUNT,
    };
    Dut d = dut_start();

    for (size_t i = 0; i < ARRAY_SIZE(holes); i++) {
        wr(&d, holes[i], 0xFFFFFFFF);
        g_assert_cmphex(rd(&d, holes[i]), ==, 0);
    }
    for (size_t i = 0; i < ARRAY_SIZE(ro_global); i++) {
        uint32_t before = rd(&d, ro_global[i]);

        wr(&d, ro_global[i], 0xA5A5A5A5);
        g_assert_cmphex(rd(&d, ro_global[i]), ==, before);
    }
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        for (size_t i = 0; i < ARRAY_SIZE(ro_ch); i++) {
            ch_wr(&d, ch, ro_ch[i], 0xFFFFFFFF);
            g_assert_cmphex(ch_rd(&d, ch, ro_ch[i]), ==, 0);
        }
    }

    /* Reserved bits of RW registers are RAZ/WI, W1S bits read 0 */
    wr(&d, CSDMA_IRQ_MASK, 0xFFFFFFFF);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_MASK), ==, CSDMA_IRQ_VALID_MASK);
    ch_wr(&d, 1, CSDMA_CH_CTRL, 0xFFFFFFF9); /* everything but START/ABORT */
    g_assert_cmphex(ch_rd(&d, 1, CSDMA_CH_CTRL), ==, 0x711);
    ch_wr(&d, 1, CSDMA_CH_DESC_LO, 0xFFFFFFE0);
    ch_wr(&d, 1, CSDMA_CH_DESC_HI, 0xFFFFFFFF);
    g_assert_cmphex(ch_rd(&d, 1, CSDMA_CH_DESC_LO), ==, 0xFFFFFFE0);
    g_assert_cmphex(ch_rd(&d, 1, CSDMA_CH_DESC_HI), ==, 0xFF);
    /* SOFT_RESET reads 0; writing 0 does nothing */
    wr(&d, CSDMA_SOFT_RESET, 0xFFFFFFFE);
    g_assert_cmphex(rd(&d, CSDMA_SOFT_RESET), ==, 0);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_MASK), ==, CSDMA_IRQ_VALID_MASK);
    dut_stop(&d);
}

static void test_single(void)
{
    Dut d = dut_start();
    int64_t t0;

    fill(&d, SRC_AREA, 64, 0x11);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 64, F_LAST, 0);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(0));
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(4));
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, ST_BUSY);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==, DESC_AREA);

    /* 64 bytes = one chunk of 8 beats: 6 + 2 + (2 + 8 + 2 + 8) cycles */
    g_assert_cmpint(t_desc(&d, SRC_AREA, DST_AREA, 64, 4), ==, 280);
    g_assert_cmpint(next_event(&d), ==, t0 + t_fetch(&d));
    expect_end_at(&d, 0, t0 + 280, ST_DONE);
    g_assert_true(irq(&d, 0));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DONE(0));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 64);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_DESC_COUNT), ==, 1);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==, DESC_AREA);
    check_copy(&d, DST_AREA, 64, 0x11);
    check_untouched(&d, DST_AREA + 64, 64);
    /* No DESC bit: no IRQ flag and DESC_IRQ_ALL clear */
    g_assert_cmpint(next_event(&d), ==, -1);
    dut_stop(&d);
}

static void test_chain(void)
{
    static const uint32_t lens[] = { 24, 300, 8, 1000 };
    Dut d = dut_start();
    uint64_t src = SRC_AREA, dst = DST_AREA;
    int64_t t0, t = 0, t_first;

    for (int i = 0; i < 4; i++) {
        bool last = i == 3;

        fill(&d, src, lens[i], i);
        put_desc(&d, DESC_AREA + i * 64, src, dst, lens[i],
                 (last ? F_LAST : 0) | (i == 1 ? F_IRQ : 0),
                 DESC_AREA + (i + 1) * 64);
        t += t_desc(&d, src, dst, lens[i], 2);
        src += 0x1000;
        dst += 0x1000;
    }
    t_first = t_desc(&d, SRC_AREA, DST_AREA, lens[0], 2);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(0));
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(2));

    /* Progress registers are exact at each descriptor boundary */
    step_to(&d, t0 + t_first - 1);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_DESC_COUNT), ==, 0);
    step_to(&d, t0 + t_first);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_DESC_COUNT), ==, 1);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, lens[0]);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==, DESC_AREA + 64);
    g_assert_false(irq(&d, 0));

    /* Descriptor 1 has the IRQ flag: DESC[0] rises when it completes */
    step_to(&d, t0 + t_first +
            t_desc(&d, SRC_AREA + 0x1000, DST_AREA + 0x1000, lens[1], 2));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DESC(0));
    g_assert_true(irq(&d, 0));
    step(&d, 10); /* an ack at the set instant would lose to the set (4.4) */
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DESC(0));
    g_assert_false(irq(&d, 0));

    expect_end_at(&d, 0, t0 + t, ST_DONE);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DONE(0));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_DESC_COUNT), ==, 4);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 1332);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==,
                    DESC_AREA + 3 * 64);
    for (int i = 0; i < 4; i++) {
        check_copy(&d, DST_AREA + i * 0x1000, lens[i], i);
    }

    /* DESC_IRQ_ALL: every descriptor raises DESC, together with DONE */
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    t0 = d.now;
    start(&d, 0, DESC_AREA + 3 * 64, C_IRQ_ALL | C_BURST(2));
    step_to(&d, t0 + t_desc(&d, SRC_AREA + 0x3000, DST_AREA + 0x3000,
                            lens[3], 2));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==,
                    CSDMA_IRQ_DESC(0) | CSDMA_IRQ_DONE(0));
    dut_stop(&d);
}

static void test_burst(void)
{
    Dut d = dut_start();

    fill(&d, SRC_AREA, 512, 0x5A);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 512, F_LAST, 0);
    for (int burst = 0; burst < 8; burst++) {
        /* 512 bytes in chunks of B = 8 << min(BURST, 4) bytes */
        uint32_t b = 1u << MIN(burst, 4);
        int64_t t0 = d.now;
        int64_t chunk = (LAT_RD + LAT_WR + 2 * b) * CYC;
        int64_t t = t_decode(&d) + (512 / (8 * b)) * chunk;

        g_assert_cmpint(t, ==, t_desc(&d, SRC_AREA, DST_AREA, 512, burst));
        qtest_memset(d.qts, DST_AREA, 0, 512);
        start(&d, 0, DESC_AREA, C_BURST(burst));
        g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CTRL), ==,
                        C_EN | C_BURST(burst));

        /* The first chunk is counted at the end of its write burst */
        step_to(&d, t0 + t_decode(&d) + chunk - 1);
        g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 0);
        step(&d, 1);
        g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 8 * b);

        expect_end_at(&d, 0, t0 + t, ST_DONE);
        check_copy(&d, DST_AREA, 512, 0x5A);
    }

    /* BURST is sampled at each descriptor fetch, not mid-descriptor */
    {
        int64_t t0 = d.now;

        start(&d, 0, DESC_AREA, C_BURST(0));
        step(&d, t_fetch(&d) + 10);
        ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_BURST(4));
        expect_end_at(&d, 0, t0 + t_desc(&d, SRC_AREA, DST_AREA, 512, 0),
                      ST_DONE);
    }
    dut_stop(&d);
}

static void test_4k_boundary(void)
{
    Dut d = dut_start();
    uint64_t src = SRC_AREA + 0xFF8;    /* 8 bytes before a source page end */
    uint64_t dst = DST_AREA + 0xF80;    /* 128 bytes before a dest page end */
    int64_t t0;

    fill(&d, src, 300, 0x33);
    put_desc(&d, DESC_AREA, src, dst, 300, F_LAST, 0);
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(4));

    /* Chunks: 8 (src page), 120 (dst page), 128, 44 (remainder: 6 beats) */
    g_assert_cmpuint(chunk_n(src, dst, 300, 4), ==, 8);
    g_assert_cmpuint(chunk_n(src + 8, dst + 8, 292, 4), ==, 120);
    g_assert_cmpuint(chunk_n(src + 128, dst + 128, 172, 4), ==, 128);
    step_to(&d, t0 + t_decode(&d) + t_chunk(&d, 8));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 8);
    step_to(&d, d.now + t_chunk(&d, 120) - 1);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 8);
    step(&d, 1);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 128);
    expect_end_at(&d, 0, t0 + t_decode(&d) + t_chunk(&d, 8) +
                  t_chunk(&d, 120) + t_chunk(&d, 128) + t_chunk(&d, 44),
                  ST_DONE);
    check_copy(&d, dst, 300, 0x33);
    check_untouched(&d, dst + 300, 8);
    dut_stop(&d);
}

/* Overlapping ranges behave as the forward chunk-by-chunk rule (4.1) */
static void test_overlap(void)
{
    Dut d = dut_start();
    uint8_t buf[72];

    fill(&d, SRC_AREA, 8, 0x40);
    put_desc(&d, DESC_AREA, SRC_AREA, SRC_AREA + 8, 64, F_LAST, 0);
    start(&d, 0, DESC_AREA, C_BURST(0));
    step(&d, t_desc(&d, SRC_AREA, SRC_AREA + 8, 64, 0));
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, ST_DONE);
    /* Each 8-byte chunk re-reads the previous chunk's output */
    qtest_memread(d.qts, SRC_AREA, buf, sizeof(buf));
    for (int i = 0; i < 72; i++) {
        g_assert_cmphex(buf[i], ==, buf[i % 8]);
    }
    dut_stop(&d);
}

/*
 * Every error code, its detection time (5.1 table) and its side effects
 * (4.2: ERROR, ERR_CODE, ERR[n], CUR_DESC on the failing descriptor).
 */
static void expect_error(Dut *d, int ch, uint64_t head, uint32_t ctrl,
                         int64_t dt, uint32_t code, uint64_t cur,
                         uint32_t bytes, uint32_t count)
{
    int64_t t0;

    step(d, 10); /* acks must not share the instant of the last set (4.4) */
    t0 = d->now;
    wr(d, CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    wr(d, CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(ch));
    start(d, ch, head, ctrl);
    if (dt == 0) {
        g_assert_cmphex(ch_rd(d, ch, CSDMA_CH_STATUS), ==, ST_ERR(code));
    } else {
        expect_end_at(d, ch, t0 + dt, ST_ERR(code));
    }
    g_assert_true(irq(d, ch));
    g_assert_cmphex(rd(d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_ERR(ch));
    g_assert_cmphex(ch_rd(d, ch, CSDMA_CH_CUR_DESC_LO), ==, (uint32_t)cur);
    g_assert_cmphex(ch_rd(d, ch, CSDMA_CH_CUR_DESC_HI), ==, cur >> 32);
    g_assert_cmpuint(ch_rd(d, ch, CSDMA_CH_BYTES_DONE), ==, bytes);
    g_assert_cmpuint(ch_rd(d, ch, CSDMA_CH_DESC_COUNT), ==, count);
}

static void test_errors(void)
{
    Dut d = dut_start();
    uint64_t dsc = DESC_AREA;
    int64_t t_ok64 = t_desc(&d, SRC_AREA, DST_AREA, 64, 4);
    int64_t t_rd8 = (LAT_RD + 8) * CYC, t_wr8 = (LAT_WR + 8) * CYC;

    fill(&d, SRC_AREA, 256, 0x77);

    /* 1 DESC_BUSERR: end of the fetch burst */
    expect_error(&d, 0, FAULT_ADDR, 0, t_fetch(&d), CSDMA_ERR_DESC_BUSERR,
                 FAULT_ADDR, 0, 0);
    /* ... also for a `next` with bits above ADDR_BITS (spec 3) */
    put_desc(&d, dsc, SRC_AREA, DST_AREA, 64, 0, (1ULL << 40) | dsc);
    expect_error(&d, 0, dsc, C_BURST(4), t_ok64 + t_fetch(&d),
                 CSDMA_ERR_DESC_BUSERR, (1ULL << 40) | dsc, 64, 1);

    /* 2 SRC_BUSERR: end of the failing chunk's read burst */
    put_desc(&d, dsc, FAULT_ADDR, DST_AREA, 64, F_LAST, 0);
    expect_error(&d, 1, dsc, C_BURST(4), t_decode(&d) + t_rd8,
                 CSDMA_ERR_SRC_BUSERR, dsc, 0, 0);
    put_desc(&d, dsc, (1ULL << 40) | SRC_AREA, DST_AREA, 64, F_LAST, 0);
    expect_error(&d, 1, dsc, C_BURST(4), t_decode(&d) + t_rd8,
                 CSDMA_ERR_SRC_BUSERR, dsc, 0, 0);
    /* Second chunk runs off the end of RAM: the first stays counted */
    put_desc(&d, dsc, RAM_END - 64, DST_AREA, 128, F_LAST, 0);
    expect_error(&d, 1, dsc, C_BURST(3),
                 t_decode(&d) + t_chunk(&d, 64) + t_rd8,
                 CSDMA_ERR_SRC_BUSERR, dsc, 64, 0);

    /* 3 DST_BUSERR: end of the write burst, and the chunk writes nothing */
    qtest_memset(d.qts, DST_AREA, 0, 256);
    put_desc(&d, dsc, SRC_AREA, RAM_END - 64, 128, F_LAST, 0);
    expect_error(&d, 2, dsc, C_BURST(3),
                 t_decode(&d) + t_chunk(&d, 64) + t_rd8 + t_wr8,
                 CSDMA_ERR_DST_BUSERR, dsc, 64, 0);
    check_copy(&d, RAM_END - 64, 64, 0x77);
    put_desc(&d, dsc, SRC_AREA, FAULT_ADDR, 64, F_LAST, 0);
    expect_error(&d, 2, dsc, C_BURST(4), t_decode(&d) + t_rd8 + t_wr8,
                 CSDMA_ERR_DST_BUSERR, dsc, 0, 0);

    /* 4 DESC_ALIGN: at the instant the fetch would begin (here: START) */
    expect_error(&d, 3, dsc + 16, 0, 0, CSDMA_ERR_DESC_ALIGN, dsc + 16, 0, 0);
    put_desc(&d, dsc, SRC_AREA, DST_AREA, 64, 0, dsc + 8);
    expect_error(&d, 3, dsc, C_BURST(4), t_ok64, CSDMA_ERR_DESC_ALIGN,
                 dsc + 8, 64, 1);

    /* 5 ZERO_LEN and 8 ADDR_ALIGN: end of decode; ZERO_LEN wins */
    put_desc(&d, dsc, SRC_AREA + 4, DST_AREA, 0, F_LAST, 0);
    expect_error(&d, 0, dsc, 0, t_decode(&d), CSDMA_ERR_ZERO_LEN, dsc, 0, 0);
    put_desc(&d, dsc, SRC_AREA + 4, DST_AREA, 64, F_LAST, 0);
    expect_error(&d, 0, dsc, 0, t_decode(&d), CSDMA_ERR_ADDR_ALIGN, dsc, 0, 0);
    put_desc(&d, dsc, SRC_AREA, DST_AREA + 1, 64, F_LAST, 0);
    expect_error(&d, 0, dsc, 0, t_decode(&d), CSDMA_ERR_ADDR_ALIGN, dsc, 0, 0);

    /* 6 CHAIN_LEN: a self-looping descriptor, 256 copies then the 257th */
    put_desc(&d, dsc, SRC_AREA, DST_AREA, 8, 0, dsc);
    expect_error(&d, 1, dsc, 0,
                 CSDMA_MAX_CHAIN * t_desc(&d, SRC_AREA, DST_AREA, 8, 0),
                 CSDMA_ERR_CHAIN_LEN, dsc, 8 * CSDMA_MAX_CHAIN,
                 CSDMA_MAX_CHAIN);

    /* 7 ABORTED is covered by test_abort */
    dut_stop(&d);
}

static void test_abort(void)
{
    Dut d = dut_start();
    int64_t t0, chunk8 = t_chunk(&d, 8);

    fill(&d, SRC_AREA, 256, 0x21);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 128, 0, DESC_AREA + 32);
    put_desc(&d, DESC_AREA + 32, SRC_AREA + 128, DST_AREA + 128, 128,
             F_LAST, 0);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_ERR(0));

    /*
     * Abort 5 ns into the 4th 8-byte chunk, still in its read burst: 3
     * chunks stay, the 4th is not counted and, as its write burst had not
     * begun, writes nothing (4.3).
     */
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(0));
    step_to(&d, t0 + t_decode(&d) + 3 * chunk8 + 5);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_ABORT);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==,
                    ST_ERR(CSDMA_ERR_ABORTED));
    g_assert_true(irq(&d, 0));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 24);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==, DESC_AREA);
    check_copy(&d, DST_AREA, 24, 0x21);
    check_untouched(&d, DST_AREA + 24, 232);
    /* PERF_CYCLES counts whole cycles of the busy time */
    g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_LO), ==,
                     (t_decode(&d) + 3 * chunk8 + 5) / CYC);
    g_assert_cmpint(next_event(&d), ==, -1);
    step(&d, 100000);
    check_untouched(&d, DST_AREA + 24, 232);

    /* Abort exactly when a chunk completes: that chunk counts (4.3, 4.4) */
    wr(&d, CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(0));
    step_to(&d, t0 + t_desc(&d, SRC_AREA, DST_AREA, 128, 0) +
            t_decode(&d) + 2 * chunk8);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_ABORT);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 128 + 16);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_DESC_COUNT), ==, 1);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CUR_DESC_LO), ==, DESC_AREA + 32);

    /* Abort during the fetch: nothing copied */
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(0));
    step(&d, 30);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_ABORT);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==,
                    ST_ERR(CSDMA_ERR_ABORTED));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 0);

    /* ABORT | START in one write: abort first, then a fresh START (2.2) */
    start(&d, 0, DESC_AREA, C_BURST(0));
    step(&d, t_decode(&d) + chunk8);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 8);
    t0 = d.now;
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_ABORT | C_START | C_BURST(4));
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, ST_BUSY);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 0);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_ERR(0));
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_ERR(0));
    expect_end_at(&d, 0, t0 + t_desc(&d, SRC_AREA, DST_AREA, 128, 4) +
                  t_desc(&d, SRC_AREA + 128, DST_AREA + 128, 128, 4),
                  ST_DONE);
    check_copy(&d, DST_AREA, 256, 0x21);

    /* ABORT while idle is ignored */
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, 0xFFFFFFFF);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_ABORT);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, ST_DONE);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, 0);
    dut_stop(&d);
}

/* Spec 4.4: internal events are applied before an access at that instant */
static void test_same_instant(void)
{
    Dut d = dut_start();
    int64_t t0, t = t_desc(&d, SRC_AREA, DST_AREA, 64, 4);

    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 64, F_LAST, 0);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);

    /* Set wins: a W1C at the instant DONE is set does not clear it */
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(4));
    step_to(&d, t0 + t);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DONE(0));
    g_assert_true(irq(&d, 0));
    step(&d, 1);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(0));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, 0);
    g_assert_false(irq(&d, 0));

    /* ABORT at the instant the chain finishes is ignored: BUSY is 0 */
    t0 = d.now;
    start(&d, 1, DESC_AREA, C_BURST(4));
    step_to(&d, t0 + t);
    ch_wr(&d, 1, CSDMA_CH_CTRL, C_EN | C_ABORT);
    g_assert_cmphex(ch_rd(&d, 1, CSDMA_CH_STATUS), ==, ST_DONE);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DONE(1));

    /* ... and a W1C of an older bit at a later instant still works */
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(1));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, 0);
    dut_stop(&d);
}

static void test_w1c_and_lines(void)
{
    Dut d = dut_start();

    fill(&d, SRC_AREA, 64, 1);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 64, F_LAST | F_IRQ, 0);
    put_desc(&d, DESC_AREA + 32, FAULT_ADDR, DST_AREA, 64, F_LAST, 0);

    /* Status bits are set whatever the mask; the line follows the mask */
    start(&d, 2, DESC_AREA, 0);
    step(&d, 10000);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==,
                    CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        g_assert_false(irq(&d, ch));
    }
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_DESC(2));
    g_assert_true(irq(&d, 2));
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_DONE(1) | CSDMA_IRQ_DESC(3));
    g_assert_false(irq(&d, 2));
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
    g_assert_true(irq(&d, 2));
    g_assert_false(irq(&d, 0) || irq(&d, 1) || irq(&d, 3));

    /* W1C: 0 bits and reserved bits change nothing; each bit clears alone */
    wr(&d, CSDMA_IRQ_STATUS, 0);
    wr(&d, CSDMA_IRQ_STATUS, ~CSDMA_IRQ_VALID_MASK);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==,
                    CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(2));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DESC(2));
    g_assert_true(irq(&d, 2));
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DESC(2));
    g_assert_false(irq(&d, 2));

    /* START does not touch IRQ_STATUS (4.2 step 1); ERR raises the line */
    wr(&d, CSDMA_IRQ_STATUS, 0);
    start(&d, 2, DESC_AREA, 0);
    step(&d, 10000);
    start(&d, 2, DESC_AREA + 32, 0);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==,
                    CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
    step(&d, 10000);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_CH_ALL(2));
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(2) | CSDMA_IRQ_DESC(2));
    g_assert_true(irq(&d, 2));
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_ERR(2));
    g_assert_false(irq(&d, 2));
    dut_stop(&d);
}

static void test_gating(void)
{
    Dut d = dut_start();
    uint64_t other = DESC_AREA + 0x100;
    int64_t t0, t;

    fill(&d, SRC_AREA, 1024, 9);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 1024, F_LAST, 0);

    /* START without ENABLE (after this write) is ignored */
    ch_wr(&d, 0, CSDMA_CH_DESC_LO, DESC_AREA);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_START);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, 0);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN);
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_START); /* clears ENABLE in the same write */
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, 0);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_CTRL), ==, 0);

    /* START while BUSY is ignored: the transfer is not restarted */
    t0 = d.now;
    t = t_desc(&d, SRC_AREA, DST_AREA, 1024, 0);
    start(&d, 0, DESC_AREA, C_BURST(0));
    step(&d, t_decode(&d) + 2 * t_chunk(&d, 8));
    ch_wr(&d, 0, CSDMA_CH_CTRL, C_EN | C_START | C_BURST(0));
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), ==, 16);

    /* DESC_LO/HI writes are ignored while BUSY */
    ch_wr(&d, 0, CSDMA_CH_DESC_LO, other);
    ch_wr(&d, 0, CSDMA_CH_DESC_HI, 0x12);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_DESC_LO), ==, DESC_AREA);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_DESC_HI), ==, 0);

    /* Clearing ENABLE while BUSY does not stop the transfer */
    ch_wr(&d, 0, CSDMA_CH_CTRL, 0);
    expect_end_at(&d, 0, t0 + t, ST_DONE);
    check_copy(&d, DST_AREA, 1024, 9);

    /* ... and once idle they are accepted again */
    ch_wr(&d, 0, CSDMA_CH_DESC_LO, other);
    ch_wr(&d, 0, CSDMA_CH_DESC_HI, 0x12);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_DESC_LO), ==, other);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_DESC_HI), ==, 0x12);
    dut_stop(&d);
}

/* Four channels at once: each keeps its own reference timing (5.2) */
static void test_channels(void)
{
    static const uint32_t lens[] = { 64, 4096, 200, 1000 };
    Dut d = dut_start();
    int64_t t0, end[CSDMA_NUM_CH];
    uint32_t bytes = 0;
    uint64_t cycles = 0;

    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        uint64_t dsc = DESC_AREA + CH_AREA(ch);

        fill(&d, SRC_AREA + CH_AREA(ch), lens[ch], 0x10 * ch);
        put_desc(&d, dsc, SRC_AREA + CH_AREA(ch), DST_AREA + CH_AREA(ch),
                 lens[ch], F_LAST, 0);
        bytes += lens[ch];
    }
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
    t0 = d.now;
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        start(&d, ch, DESC_AREA + CH_AREA(ch), C_BURST(ch + 1));
        end[ch] = t0 + t_desc(&d, SRC_AREA + CH_AREA(ch),
                              DST_AREA + CH_AREA(ch), lens[ch], ch + 1);
        cycles += (end[ch] - t0) / CYC;
    }
    /* Completion order 0, 2, 3, 1; each line rises on its own */
    expect_end_at(&d, 0, end[0], ST_DONE);
    g_assert_true(irq(&d, 0));
    expect_end_at(&d, 2, end[2], ST_DONE);
    g_assert_true(irq(&d, 2));
    g_assert_false(irq(&d, 1) || irq(&d, 3));
    expect_end_at(&d, 3, end[3], ST_DONE);
    expect_end_at(&d, 1, end[1], ST_DONE);
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        g_assert_true(irq(&d, ch));
        check_copy(&d, DST_AREA + CH_AREA(ch), lens[ch], 0x10 * ch);
        g_assert_cmpuint(ch_rd(&d, ch, CSDMA_CH_BYTES_DONE), ==, lens[ch]);
    }
    /* PERF_CYCLES adds each channel's busy time (spec 7) */
    g_assert_cmpuint(rd(&d, CSDMA_PERF_BYTES_LO), ==, bytes);
    g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_LO), ==, cycles);
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DONE(1));
    g_assert_false(irq(&d, 1));
    g_assert_true(irq(&d, 0));
    dut_stop(&d);
}

static void test_soft_reset(void)
{
    Dut d = dut_start();
    int64_t t;

    fill(&d, SRC_AREA, 4096, 3);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 4096, F_LAST | F_IRQ, 0);
    put_desc(&d, DESC_AREA + 32, SRC_AREA, DST_AREA + 0x2000, 64, F_LAST, 0);
    start(&d, 1, DESC_AREA + 32, 0);
    step(&d, 10000);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_VALID_MASK);
    g_assert_true(irq(&d, 1));
    g_assert_cmpuint(rd(&d, CSDMA_PERF_BYTES_LO), ==, 64);

    t = t_desc(&d, SRC_AREA, DST_AREA, 4096, 0);
    start(&d, 0, DESC_AREA, C_BURST(0) | C_IRQ_ALL);
    step(&d, t / 2);
    g_assert_cmpuint(ch_rd(&d, 0, CSDMA_CH_BYTES_DONE), >, 0);

    wr(&d, CSDMA_SOFT_RESET, CSDMA_SOFT_RESET_RST);
    g_assert_false(irq(&d, 0) || irq(&d, 1));
    for (uint32_t off = CSDMA_SOFT_RESET; off < 0x100; off += 4) {
        g_assert_cmphex(rd(&d, off), ==, 0);
    }
    for (int ch = 0; ch < CSDMA_NUM_CH; ch++) {
        for (uint32_t reg = 0; reg < CSDMA_CH_STRIDE; reg += 4) {
            g_assert_cmphex(ch_rd(&d, ch, reg), ==, 0);
        }
    }
    g_assert_cmpint(next_event(&d), ==, -1);
    /* The stopped channel never completes */
    step(&d, t);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, 0);
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, 0);

    /* ... and the block works normally afterwards */
    qtest_memset(d.qts, DST_AREA, 0, 4096);
    start(&d, 0, DESC_AREA, 0);
    step(&d, t_desc(&d, SRC_AREA, DST_AREA, 4096, 0));
    g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==, ST_DONE);
    check_copy(&d, DST_AREA, 4096, 3);
    dut_stop(&d);
}

/* PERF_* are 64-bit and only change when chunks complete / channels idle */
static void test_perf(void)
{
    Dut d = dut_start();
    int64_t t = t_desc(&d, SRC_AREA, DST_AREA, 2048, 4);

    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 2048, F_LAST, 0);
    for (int i = 0; i < 3; i++) {
        start(&d, i, DESC_AREA, C_BURST(4));
        step(&d, t / 2);
        /* Busy time is added only when the channel leaves BUSY */
        g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_LO), ==, i * (t / CYC));
        g_assert_cmpuint(rd(&d, CSDMA_PERF_BYTES_LO), ==,
                         i * 2048 + ch_rd(&d, i, CSDMA_CH_BYTES_DONE));
        step(&d, t - t / 2);
        g_assert_cmphex(ch_rd(&d, i, CSDMA_CH_STATUS), ==, ST_DONE);
    }
    g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_LO), ==, 3 * (t / CYC));
    g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_HI), ==, 0);
    g_assert_cmpuint(rd(&d, CSDMA_PERF_BYTES_LO), ==, 3 * 2048);
    g_assert_cmpuint(rd(&d, CSDMA_PERF_BYTES_HI), ==, 0);
    dut_stop(&d);
}

/* lat-rd / lat-wr properties feed the timing formulas (spec 5) */
static void test_latency_props(void)
{
    Dut d = dut_start_args(5, 9, "");
    int64_t t0, t = t_desc(&d, SRC_AREA, DST_AREA + 8, 1000, 3);

    /* (5 + 4) + 2 cycles, then chunks of (5 + 9 + 2b) */
    g_assert_cmpint(t_decode(&d), ==, 110);
    fill(&d, SRC_AREA, 1000, 0x66);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA + 8, 1000, F_LAST, 0);
    t0 = d.now;
    start(&d, 0, DESC_AREA, C_BURST(3));
    expect_end_at(&d, 0, t0 + t, ST_DONE);
    check_copy(&d, DST_AREA + 8, 1000, 0x66);
    dut_stop(&d);
}

static void test_fault_injection(void)
{
    static const struct {
        const char *kind;
        uint32_t code;
    } kinds[] = {
        { "desc", CSDMA_ERR_DESC_BUSERR },
        { "src", CSDMA_ERR_SRC_BUSERR },
        { "dst", CSDMA_ERR_DST_BUSERR },
    };
    uint32_t seen[2][32];

    /* Rate 100: the first access of the chosen kind fails, on time */
    for (size_t k = 0; k < ARRAY_SIZE(kinds); k++) {
        g_autofree char *args = g_strdup_printf(
            "-global chipsim-dma.fault-kind=%s "
            "-global chipsim-dma.fault-rate=100", kinds[k].kind);
        Dut d = dut_start_args(LAT_RD, LAT_WR, args);
        int64_t dt[] = {
            t_fetch(&d),
            t_decode(&d) + (LAT_RD + 8) * CYC,
            t_decode(&d) + t_chunk(&d, 64),
        };

        put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 64, F_LAST, 0);
        expect_error(&d, 0, DESC_AREA, C_BURST(4), dt[k], kinds[k].code,
                     DESC_AREA, 0, 0);
        dut_stop(&d);
    }

    /* Rate 30, fixed seed: some chunks fail, and identically every run */
    for (int run = 0; run < 2; run++) {
        Dut d = dut_start_args(LAT_RD, LAT_WR,
                               "-global chipsim-dma.fault-kind=dst "
                               "-global chipsim-dma.fault-rate=30 "
                               "-global chipsim-dma.fault-seed=1234");
        int fails = 0;

        put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 256, F_LAST, 0);
        for (int i = 0; i < 32; i++) {
            start(&d, 0, DESC_AREA, C_BURST(0));
            step(&d, t_desc(&d, SRC_AREA, DST_AREA, 256, 0));
            seen[run][i] = ch_rd(&d, 0, CSDMA_CH_BYTES_DONE);
            fails += seen[run][i] != 256;
            g_assert_cmphex(ch_rd(&d, 0, CSDMA_CH_STATUS), ==,
                            seen[run][i] == 256 ? ST_DONE :
                            ST_ERR(CSDMA_ERR_DST_BUSERR));
        }
        g_assert_cmpint(fails, ==, 32); /* 32 chunks each: p(clean) ~ 0 */
        dut_stop(&d);
    }
    g_assert_cmpmem(seen[0], sizeof(seen[0]), seen[1], sizeof(seen[1]));
}

/* ---- Migration of a transfer in flight ----------------------------------- */

static void wait_migration(QTestState *qts)
{
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            qts, "{ 'execute': 'query-migrate' }");
        const char *st = qdict_get_try_str(rsp, "status");
        bool done = st && !strcmp(st, "completed");

        g_assert(!st || strcmp(st, "failed"));
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(1000);
    }
}

static void test_migration(void)
{
    g_autofree char *dir = g_dir_make_tmp("chipsim-dma-XXXXXX", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s/vm.mig", dir);
    Dut d = dut_start();
    int64_t t, t_mid, base;
    uint32_t bytes_mid;

    /* Two descriptors with a DESC interrupt in between */
    fill(&d, SRC_AREA, 8192, 0x4D);
    put_desc(&d, DESC_AREA, SRC_AREA, DST_AREA, 4096, F_IRQ, DESC_AREA + 32);
    put_desc(&d, DESC_AREA + 32, SRC_AREA + 4096, DST_AREA + 4096, 4096,
             F_LAST, 0);
    t = 2 * t_desc(&d, SRC_AREA, DST_AREA, 4096, 1);
    wr(&d, CSDMA_IRQ_MASK, CSDMA_IRQ_CH_ALL(3));
    start(&d, 3, DESC_AREA, C_BURST(1));
    /* Save 3 ns into a chunk's read burst, inside the first descriptor */
    t_mid = t_decode(&d) + 21 * t_chunk(&d, 16) + 3;
    step(&d, t_mid);
    bytes_mid = ch_rd(&d, 3, CSDMA_CH_BYTES_DONE);
    g_assert_cmpuint(bytes_mid, ==, 21 * 16);

    qtest_qmp_assert_success(d.qts, "{ 'execute': 'stop' }");
    qtest_qmp_assert_success(d.qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(d.qts);
    dut_stop(&d);

    /* Destination: a fresh QEMU whose virtual clock has its own origin */
    d.qts = qtest_initf("-machine virt,gic-version=3 -m 128M -display none "
                        "-incoming defer");
    qtest_irq_intercept_out_named(d.qts, DEV_PATH, "sysbus-irq");
    qtest_qmp_assert_success(d.qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(d.qts);
    qtest_qmp_assert_success(d.qts, "{ 'execute': 'cont' }");
    d.now = qtest_clock_step(d.qts, 1);
    base = d.now - 1 - t_mid; /* destination time of the START write */

    g_assert_cmpuint(ch_rd(&d, 3, CSDMA_CH_BYTES_DONE), ==, bytes_mid);
    g_assert_cmphex(rd(&d, CSDMA_IRQ_MASK), ==, CSDMA_IRQ_CH_ALL(3));

    /* The rest of the chain keeps its exact timing */
    step_to(&d, base + t / 2 - 1);
    g_assert_false(irq(&d, 3));
    step(&d, 1);
    g_assert_true(irq(&d, 3));
    g_assert_cmphex(rd(&d, CSDMA_IRQ_STATUS), ==, CSDMA_IRQ_DESC(3));
    step(&d, 10);
    wr(&d, CSDMA_IRQ_STATUS, CSDMA_IRQ_DESC(3));
    expect_end_at(&d, 3, base + t, ST_DONE);
    g_assert_true(irq(&d, 3));
    check_copy(&d, DST_AREA, 8192, 0x4D);
    g_assert_cmpuint(rd(&d, CSDMA_PERF_CYCLES_LO), ==, t / CYC);
    dut_stop(&d);
    unlink(uri + strlen("file:"));
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/chipsim-dma/reset-values", test_reset_values);
    qtest_add_func("/chipsim-dma/raz-wi", test_raz_wi);
    qtest_add_func("/chipsim-dma/single", test_single);
    qtest_add_func("/chipsim-dma/chain", test_chain);
    qtest_add_func("/chipsim-dma/burst", test_burst);
    qtest_add_func("/chipsim-dma/4k-boundary", test_4k_boundary);
    qtest_add_func("/chipsim-dma/overlap", test_overlap);
    qtest_add_func("/chipsim-dma/errors", test_errors);
    qtest_add_func("/chipsim-dma/abort", test_abort);
    qtest_add_func("/chipsim-dma/same-instant", test_same_instant);
    qtest_add_func("/chipsim-dma/w1c-and-lines", test_w1c_and_lines);
    qtest_add_func("/chipsim-dma/gating", test_gating);
    qtest_add_func("/chipsim-dma/channels", test_channels);
    qtest_add_func("/chipsim-dma/soft-reset", test_soft_reset);
    qtest_add_func("/chipsim-dma/perf", test_perf);
    qtest_add_func("/chipsim-dma/latency-props", test_latency_props);
    qtest_add_func("/chipsim-dma/fault-injection", test_fault_injection);
    qtest_add_func("/chipsim-dma/migration", test_migration);

    return g_test_run();
}
