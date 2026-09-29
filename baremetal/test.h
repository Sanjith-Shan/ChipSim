/* SPDX-License-Identifier: MIT */
/*
 * Tiny test framework. A test returns 0 on pass; on failure it calls
 * test_fail() (usually through CHECK/CHECK_EQ) and returns -1.
 * Output, one test per block:
 *   [ RUN ] name
 *   [ OK ] name            or   [FAIL] name: reason
 */
#ifndef BM_TEST_H
#define BM_TEST_H

#include <stdbool.h>
#include <stdint.h>

struct test_case {
	const char *name;
	int (*fn)(unsigned ch);
	bool per_channel;  /* run once per DMA channel, named "name/chN" */
	bool needs_dma;    /* skipped (reported as FAIL) if the DMA block is missing */
	bool no_setup;     /* do not soft-reset the block first (power-on state checks) */
};

void test_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void test_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define CHECK(cond, ...)                                                     \
	do {                                                                 \
		if (!(cond)) {                                               \
			test_fail(__VA_ARGS__);                              \
			return -1;                                           \
		}                                                            \
	} while (0)

#define CHECK_EQ(what, got, expected)                                        \
	do {                                                                 \
		uint64_t _g = (got), _e = (expected);                        \
		if (_g != _e) {                                              \
			test_fail("%s = 0x%lx, expected 0x%lx", (what), _g, _e); \
			return -1;                                           \
		}                                                            \
	} while (0)

/* Propagate a helper's failure (the helper already reported it). */
#define TRY(expr)                                                            \
	do {                                                                 \
		if ((expr) != 0)                                             \
			return -1;                                           \
	} while (0)

/* Test tables (tests_platform.c, tests_dma.c) */
extern const struct test_case platform_tests[];
extern const unsigned platform_tests_count;
extern const struct test_case dma_tests[];
extern const unsigned dma_tests_count;
extern const struct test_case dma_fault_tests[];
extern const unsigned dma_fault_tests_count;

/* Set by the dma_probe test; DMA tests are skipped (as failures) without it. */
extern bool g_dma_present;

/* Called by the runner before every DMA test: clean block, clean logs, empty arena. */
void dma_test_setup(void);

#endif
