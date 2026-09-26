/* SPDX-License-Identifier: MIT */
/* Freestanding helpers: mem*, test patterns, a bump allocator for DMA buffers. */
#ifndef BM_LIB_H
#define BM_LIB_H

#include <stddef.h>
#include <stdint.h>

void *memset(void *s, int c, size_t n);
void *memcpy(void *dst, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);

/* Fill with the xorshift32 byte stream defined for MF in docs/CONTRACT.md. */
void fill_pattern(void *p, size_t n, uint32_t seed);

/* Index of the first differing byte, or -1 if equal. */
long mem_first_diff(const void *a, const void *b, size_t n);

/* Index of the first byte != c, or -1 if all bytes equal c. */
long mem_first_not(const void *p, int c, size_t n);

/*
 * DMA arena (linker.ld): plain RAM that the DMA master and the CPU both see.
 * arena_reset() frees everything; each test starts from an empty arena.
 */
void arena_reset(void);
void *arena_alloc(size_t size, size_t align);

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

#endif
