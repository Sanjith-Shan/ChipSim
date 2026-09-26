/* SPDX-License-Identifier: MIT */
#ifndef BM_POWER_H
#define BM_POWER_H

/* PSCI SYSTEM_OFF through whichever conduit works; never returns. */
void platform_poweroff(void) __attribute__((noreturn));

#endif
