/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The kwemu software CPU of the running CPU (arch/wasm/mm/tlb.c), and the
 * word of pending interrupts it polls (asm/irq.h).
 */

#ifndef _ASM_WASM_KWCPU_H
#define _ASM_WASM_KWCPU_H

#include <linux/smp.h>
#include <asm/kw_emu.h>

#ifdef CONFIG_SMP
/* CPU 0's is static (tlb.c); the others' come from memblock (setup.c). */
extern struct kw_cpu *kw_cpus[NR_CPUS];
#define wasm_kw_cpu (kw_cpus[raw_smp_processor_id()])
/* A secondary CPU sets up its kwemu (tlb.c). */
void kw_cpu_start(void);
#else
extern struct kw_cpu *const wasm_kw_cpu;
#endif

#endif /* _ASM_WASM_KWCPU_H */
