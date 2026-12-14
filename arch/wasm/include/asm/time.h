/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_TIME_H
#define _ASM_WASM_TIME_H

#ifdef CONFIG_SMP
#include <linux/percpu.h>

/* Expiry (monotonic ns) of this CPU's one-shot clockevent, or -1. */
DECLARE_PER_CPU(long long, kw_timer_expiry);
#define wasm_timer_expiry (*this_cpu_ptr(&kw_timer_expiry))
/* A secondary CPU starts its clockevent (smp.c). */
void kw_timer_start_cpu(void);
#else
/* Expiry (monotonic ns) of the one-shot clockevent, or -1. */
extern long long wasm_timer_expiry;
#endif

#endif /* _ASM_WASM_TIME_H */
