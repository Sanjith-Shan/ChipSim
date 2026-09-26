/* SPDX-License-Identifier: MIT */
/*
 * PL011 UART at 0x09000000 (QEMU virt), polled transmit only.
 * Register offsets from the PL011 TRM (Arm DDI 0183): DR 0x000, FR 0x018,
 * LCR_H 0x02C, CR 0x030.
 */
#include "arch.h"
#include "console.h"

#define PL011_BASE	0x09000000UL
#define PL011_DR	0x000
#define PL011_FR	0x018
#define PL011_LCR_H	0x02C
#define PL011_CR	0x030

#define FR_TXFF		(1u << 5)	/* transmit FIFO full */
#define LCR_H_WLEN8	(3u << 5)
#define LCR_H_FEN	(1u << 4)
#define CR_UARTEN	(1u << 0)
#define CR_TXE		(1u << 8)

void console_init(void)
{
	uint32_t cr = mmio_read32(PL011_BASE + PL011_CR);

	/*
	 * U-Boot leaves the UART configured. Booted straight from QEMU it is at
	 * its reset state; enable it with 8N1 and FIFOs. The baud divisor does
	 * not matter on the virtual platform.
	 */
	if ((cr & (CR_UARTEN | CR_TXE)) != (CR_UARTEN | CR_TXE)) {
		mmio_write32(PL011_BASE + PL011_CR, 0);
		mmio_write32(PL011_BASE + PL011_LCR_H, LCR_H_WLEN8 | LCR_H_FEN);
		mmio_write32(PL011_BASE + PL011_CR, cr | CR_UARTEN | CR_TXE);
	}
}

static void uart_tx(char c)
{
	while (mmio_read32(PL011_BASE + PL011_FR) & FR_TXFF)
		;
	mmio_write32(PL011_BASE + PL011_DR, (uint8_t)c);
}

void console_putc(char c)
{
	if (c == '\n')
		uart_tx('\r');
	uart_tx(c);
}

void console_puts(const char *s)
{
	while (*s)
		console_putc(*s++);
}

static void put_num(uint64_t v, unsigned base, int width, char pad, bool neg)
{
	char buf[24];
	int n = 0;

	do {
		unsigned d = v % base;
		buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	} while (v);
	if (neg)
		buf[n++] = '-';
	for (; width > n; width--)
		console_putc(pad);
	while (n)
		console_putc(buf[--n]);
}

void kvprintf(const char *fmt, va_list ap)
{
	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			console_putc(*fmt);
			continue;
		}
		fmt++;
		char pad = ' ';
		bool left = false;
		int width = 0;
		bool is_long = false;

		if (*fmt == '-') {
			left = true;
			fmt++;
		}
		if (*fmt == '0') {
			pad = '0';
			fmt++;
		}
		while (*fmt >= '0' && *fmt <= '9')
			width = width * 10 + (*fmt++ - '0');
		while (*fmt == 'l') {
			is_long = true;
			fmt++;
		}

		switch (*fmt) {
		case 'c':
			console_putc((char)va_arg(ap, int));
			break;
		case 's': {
			const char *s = va_arg(ap, const char *);
			int len = 0;

			if (!s)
				s = "(null)";
			while (s[len])
				len++;
			if (!left)
				for (int i = len; i < width; i++)
					console_putc(' ');
			console_puts(s);
			if (left)
				for (int i = len; i < width; i++)
					console_putc(' ');
			break;
		}
		case 'd': {
			int64_t v = is_long ? va_arg(ap, int64_t) : va_arg(ap, int);
			put_num(v < 0 ? (uint64_t)-v : (uint64_t)v, 10, width, pad, v < 0);
			break;
		}
		case 'u':
			put_num(is_long ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 10,
				width, pad, false);
			break;
		case 'x':
			put_num(is_long ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16,
				width, pad, false);
			break;
		case 'p':
			console_puts("0x");
			put_num((uintptr_t)va_arg(ap, void *), 16, width, pad, false);
			break;
		case '%':
			console_putc('%');
			break;
		case '\0':
			return;
		default:
			console_putc('%');
			console_putc(*fmt);
			break;
		}
	}
}

void kprintf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	kvprintf(fmt, ap);
	va_end(ap);
}
