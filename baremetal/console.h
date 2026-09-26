/* SPDX-License-Identifier: MIT */
/* PL011 polled console and a small printf: %c %s %d %u %x %p, 'l' length, '0' flag, width. */
#ifndef BM_CONSOLE_H
#define BM_CONSOLE_H

#include <stdarg.h>

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
void kvprintf(const char *fmt, va_list ap);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
