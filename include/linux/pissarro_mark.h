/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DEBUG ONLY, not for upstream: boot-stage breadcrumbs for bring-up of the
 * Xiaomi pissarro (MT6877) without a UART. The stage code goes to bits
 * 23:16 of the RGU non-reset register 2, which survives a watchdog reset
 * and is printed by the preloader on the next boot.
 */
#ifndef _LINUX_PISSARRO_MARK_H
#define _LINUX_PISSARRO_MARK_H

#ifdef CONFIG_PISSARRO_BOOT_MARKS
void pissarro_mark(unsigned int code);
#else
static inline void pissarro_mark(unsigned int code) { }
#endif

#endif
