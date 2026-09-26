/* SPDX-License-Identifier: MIT */
#include "lib.h"
#include "exc.h"

/*
 * GCC may emit calls to memset/memcpy/memcmp even in freestanding code, so
 * they must exist. Byte loops keep every access aligned (the MMU is off, see
 * arch.h); -fno-tree-loop-distribute-patterns stops GCC turning these loops
 * back into calls to themselves.
 */
void *memset(void *s, int c, size_t n)
{
	uint8_t *p = s;

	while (n--)
		*p++ = (uint8_t)c;
	return s;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	while (n--)
		*d++ = *s++;
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	for (; n; n--, x++, y++)
		if (*x != *y)
			return *x - *y;
	return 0;
}

void fill_pattern(void *p, size_t n, uint32_t seed)
{
	uint8_t *b = p;
	uint32_t s = seed ? seed : 1;

	while (n--) {
		s ^= s << 13;
		s ^= s >> 17;
		s ^= s << 5;
		*b++ = (uint8_t)s;
	}
}

long mem_first_diff(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	for (size_t i = 0; i < n; i++)
		if (x[i] != y[i])
			return (long)i;
	return -1;
}

long mem_first_not(const void *p, int c, size_t n)
{
	const uint8_t *x = p;

	for (size_t i = 0; i < n; i++)
		if (x[i] != (uint8_t)c)
			return (long)i;
	return -1;
}

extern uint8_t __dma_arena_start[], __dma_arena_end[];
static uintptr_t arena_next;

void arena_reset(void)
{
	arena_next = (uintptr_t)__dma_arena_start;
}

void *arena_alloc(size_t size, size_t align)
{
	uintptr_t p;

	if (!arena_next)
		arena_reset();
	p = (arena_next + align - 1) & ~(uintptr_t)(align - 1);
	if (p + size > (uintptr_t)__dma_arena_end)
		panic("DMA arena exhausted (%lu bytes requested)", (uint64_t)size);
	arena_next = p + size;
	return (void *)p;
}
