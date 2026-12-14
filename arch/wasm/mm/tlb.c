/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The kwemu software CPU: one per kernel CPU. Its translation cache plays
 * the role of the TLB for the currently loaded user page table.
 *
 * SMP: each CPU's kwemu belongs to its own thread, so another CPU's TLB is
 * flushed by an IPI to it (smp_call_function_many(), waiting for the
 * answer), to the CPUs in the mm's mm_cpumask: those whose kwemu has that
 * page table loaded (switch_mm() keeps it so), except those in lazy TLB
 * mode, which flush when they use the mm again (below). Pages and page
 * tables are freed only after such a flush (mmu_gather), and the software
 * uaccess walk (fault.c) has no poll point between its walk and the end of
 * its copy, so a CPU that is copying cannot answer before it is done.
 * A PTE that only gains access needs no other CPU's flush
 * (update_mmu_cache_range()). Nor is a CPU waited for while its kwemu
 * compiles (kw_flush_later()).
 */

#include <linux/init.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <asm/cacheflush.h>
#include <asm/hwcap.h>
#include <asm/irq.h>
#include <asm/kwcpu.h>
#include <asm/mmu_context.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>

static u64 kw_cpu_storage[KW_CPU_SIZE / sizeof(u64)] __aligned(64);

#ifdef CONFIG_SMP
struct kw_cpu *kw_cpus[NR_CPUS] = { (struct kw_cpu *)kw_cpu_storage };

/* The mm whose page table this CPU's kwemu walks. */
static DEFINE_PER_CPU(struct mm_struct *, kw_loaded_mm_pcpu);
#define kw_loaded_mm (*this_cpu_ptr(&kw_loaded_mm_pcpu))
#else
struct kw_cpu *const wasm_kw_cpu = (struct kw_cpu *)kw_cpu_storage;

/* The mm whose page table the emulator currently walks. */
static struct mm_struct *kw_loaded_mm;
#endif

static int __init kw_cpu_setup(void)
{
	struct kw_cpu *cpu = wasm_kw_cpu;

	if (kw_abi_version() != KW_ABI_VERSION)
		panic("kwemu ABI version %u, kernel expects %u",
		      kw_abi_version(), KW_ABI_VERSION);
	kw_cpu_init(cpu);
	kw_isa_init(cpu);
	cpu->phys_base = 0;
	cpu->irq_pending = &wasm_host_irqs;
	kw_set_pgd(cpu, __pa(swapper_pg_dir));
	kw_loaded_mm = &init_mm;
	return 0;
}
early_initcall(kw_cpu_setup);

#ifdef CONFIG_SMP
/* A secondary CPU sets up its kwemu (smp.c), with the ISA CPU 0 enabled. */
void kw_cpu_start(void)
{
	struct kw_cpu *cpu = wasm_kw_cpu;

	kw_cpu_init(cpu);
	kw_set_isa(cpu, kw_isa_enabled());
	cpu->phys_base = 0;
	cpu->irq_pending = kw_irq_word_of(smp_processor_id());
	kw_set_pgd(cpu, __pa(swapper_pg_dir));
	kw_loaded_mm = &init_mm;
}
#endif

#ifdef CONFIG_SMP
/*
 * Lazy TLB: running a kthread or idle, a CPU keeps the user mm it had
 * (kw_loaded_mm, still in that mm's mm_cpumask) without using it. A flush
 * does not wait for such a CPU (an idle one would have to wake its host
 * thread): it marks the CPU stale instead, and the CPU flushes when it
 * switches back to that mm (as x86 does). The pairing:
 *   flusher:          stale = 1; smp_mb(); lazy?  skip : IPI
 *   back to the mm:   lazy = 0;  smp_mb(); stale? flush
 * so either the flusher sees the CPU in use and waits for it, or the CPU
 * sees the mark. A lazy CPU runs no user code and does no uaccess walk
 * (its task has no mm; kthread_use_mm() goes through switch_mm()), and
 * kwemu walks the table only when it runs user code and caches no table
 * entries, so page tables may be freed without its answer as well (x86
 * still waits then, for its hardware's speculative walks). Switching to
 * another mm drops everything anyway (kw_set_pgd()).
 */
static DEFINE_PER_CPU(int, kw_tlb_lazy);
static DEFINE_PER_CPU(int, kw_tlb_stale);

void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk)
{
	if (mm != &init_mm)
		this_cpu_write(kw_tlb_lazy, 1);
}

/*
 * The yield to the host every 20 ms while the guest is busy (traps.c, irq.c).
 * The host's event loop may take milliseconds there (on a secondary: the
 * engine's finalizers and collections of freed JIT modules; on CPU 0 the
 * devices too), and the CPU takes no interrupt meanwhile. It runs no user
 * code and does no uaccess walk in it, so a flush need not wait for it: it
 * counts as lazy (above) until it is back, and then flushes everything if a
 * flusher marked it, before it runs user code again. A kthread may already
 * be in lazy TLB mode; keep it so across the yield.
 */
void kw_yield_to_host(void)
{
	bool was_lazy = this_cpu_read(kw_tlb_lazy);

	if (!was_lazy)
		smp_store_release(this_cpu_ptr(&kw_tlb_lazy), 1);
	wasm_yield();
	if (!was_lazy) {
		this_cpu_write(kw_tlb_lazy, 0);
		smp_mb();
		if (this_cpu_read(kw_tlb_stale)) {
			this_cpu_write(kw_tlb_stale, 0);
			kw_flush_tlb_all(wasm_kw_cpu);
		}
	}
}
#endif

void switch_mm(struct mm_struct *prev, struct mm_struct *next,
	       struct task_struct *task)
{
#ifdef CONFIG_SMP
	if (next == kw_loaded_mm) {
		if (this_cpu_read(kw_tlb_lazy)) {
			this_cpu_write(kw_tlb_lazy, 0);
			smp_mb();
			if (this_cpu_read(kw_tlb_stale)) {
				this_cpu_write(kw_tlb_stale, 0);
				kw_flush_tlb_all(wasm_kw_cpu);
			}
		}
		return;
	}
	/* In use from here: a flusher that sees the mask bit below waits. */
	this_cpu_write(kw_tlb_lazy, 0);
	smp_mb();
	this_cpu_write(kw_tlb_stale, 0);
#else
	if (next == kw_loaded_mm)
		return;
#endif
#ifdef CONFIG_SMP
	/*
	 * In the mask before the page table is loaded: a flush from now on
	 * reaches this CPU, and kw_set_pgd() drops everything older. The
	 * previous mm is still referenced (lazy TLB refcount), and nothing of
	 * it stays cached here.
	 */
	cpumask_set_cpu(smp_processor_id(), mm_cpumask(next));
	kw_set_pgd(wasm_kw_cpu, __pa(next->pgd));
	cpumask_clear_cpu(smp_processor_id(), mm_cpumask(kw_loaded_mm));
#else
	kw_set_pgd(wasm_kw_cpu, __pa(next->pgd));
#endif
	kw_loaded_mm = next;
}

#ifdef CONFIG_SMP
struct kw_flush {
	struct mm_struct *mm;	/* NULL: every mm */
	unsigned long start, end;	/* end 0: the whole mm */
};

static void kw_flush_local(void *info)
{
	const struct kw_flush *f = info;

	if (f->mm && f->mm != kw_loaded_mm)
		return;
	if (f->end)
		kw_flush_tlb_range(wasm_kw_cpu, f->start, f->end);
	else
		kw_flush_tlb_all(wasm_kw_cpu);
}

/*
 * Whether @cpu may flush later instead of answering a flush now: it is in
 * lazy TLB mode (above; kw_yield_to_host() too), or its kwemu is inside a
 * JIT compile, a few hundred microseconds of host time in which the CPU
 * takes no interrupt (kw_emu.h, "Flushes during a JIT compile"). In one, kwemu runs no user
 * code and reads no user memory or page table, and at its end, if it sees
 * flush_all, it flushes everything (as kw_flush_tlb_all()) before it runs
 * user code again. The same pairing as for lazy TLB:
 *   flusher:  flush_all = 1; smp_mb();      jit_busy (acquire)?  skip : IPI
 *   kwemu:    jit_busy = 0;  full barrier;  flush_all (xchg 0)?  flush
 * The acquires pair with kwemu's release store of jit_busy = 1 (and with
 * kw_yield_to_host()'s of kw_tlb_lazy), so the user stores that CPU made
 * before are visible here before the caller frees or reuses their pages
 * (as csd_unlock() makes them when the CPU answers). A flush of a range becomes a flush of everything there.
 */
static bool kw_flush_later(int cpu)
{
	struct kw_cpu *k = kw_cpus[cpu];

	if (READ_ONCE(per_cpu(kw_tlb_lazy, cpu))) {
		WRITE_ONCE(per_cpu(kw_tlb_stale, cpu), 1);
		smp_mb();
		if (smp_load_acquire(&per_cpu(kw_tlb_lazy, cpu)))
			return true;
	}
	if (READ_ONCE(k->jit_busy)) {
		WRITE_ONCE(k->flush_all, 1);
		smp_mb();
		if (smp_load_acquire(&k->jit_busy))
			return true;
	}
	return false;
}

/*
 * Flush here and on every other CPU in @mask (every online CPU if NULL),
 * waiting for those that cannot flush later.
 */
static void kw_flush_cpus(const struct cpumask *mask, struct kw_flush *f)
{
	int self = get_cpu(), cpu;
	cpumask_t wait;

	kw_flush_local(f);
	cpumask_clear(&wait);
	for_each_cpu(cpu, mask ?: cpu_online_mask) {
		if (cpu != self && !kw_flush_later(cpu))
			__cpumask_set_cpu(cpu, &wait);
	}
	if (!cpumask_empty(&wait))
		smp_call_function_many(&wait, kw_flush_local, f, true);
	put_cpu();
}

/* Flush here and on every other CPU that has @mm loaded. */
static void kw_flush_mm(struct mm_struct *mm, unsigned long start,
			unsigned long end)
{
	struct kw_flush f = { .mm = mm, .start = start, .end = end };

	kw_flush_cpus(mm_cpumask(mm), &f);
}

/*
 * Every CPU. One in lazy TLB mode need not answer either: it flushes when
 * it takes its mm again, and another mm drops everything (kw_set_pgd()).
 */
void flush_tlb_all(void)
{
	struct kw_flush f = { };

	kw_flush_cpus(NULL, &f);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	kw_flush_mm(mm, 0, 0);
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr)
{
	kw_flush_mm(vma->vm_mm, addr & PAGE_MASK, (addr & PAGE_MASK) + PAGE_SIZE);
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	kw_flush_mm(vma->vm_mm, start, end);
}

/*
 * A PTE that became present, writable, young or dirty with the same page
 * (the cases that end here, and the spurious-fault flush) needs no other
 * CPU's flush: kwemu caches only translations that allowed the access
 * when they were filled, never a non-present or narrower entry that would
 * hide the new one (separate read and write TLBs; a miss walks the table),
 * so another CPU at worst walks again. Every change that removes access or
 * moves the page flushes first (ptep_clear_flush(), flush_tlb_*()). The
 * local flush only mirrors riscv's update_mmu_cache_range().
 */
void update_mmu_cache_range(struct vm_fault *vmf, struct vm_area_struct *vma,
			    unsigned long addr, pte_t *ptep, unsigned int nr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr,
				   addr + (unsigned long)nr * PAGE_SIZE);
}

void kw_flush_tlb_fix_spurious_fault(struct vm_area_struct *vma,
				     unsigned long addr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
				   (addr & PAGE_MASK) + PAGE_SIZE);
}

/*
 * The fault path's update (pgtable.h; generic: compare, then a plain store
 * of @entry, built from an older read): keep a D bit set since.
 */
int ptep_set_access_flags(struct vm_area_struct *vma, unsigned long address,
			  pte_t *ptep, pte_t entry, int dirty)
{
	unsigned long old = pte_val(READ_ONCE(*ptep)), new;

	do {
		new = pte_val(entry) | (old & _PAGE_DIRTY);
		if (old == new)
			return 0;
	} while (!try_cmpxchg(&pte_val(*ptep), &old, new));
	kw_flush_tlb_fix_spurious_fault(vma, address);
	return 1;
}
#else
void flush_tlb_all(void)
{
	kw_flush_tlb_all(wasm_kw_cpu);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	if (mm == kw_loaded_mm)
		kw_flush_tlb_all(wasm_kw_cpu);
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
				   (addr & PAGE_MASK) + PAGE_SIZE);
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, start, end);
}

void update_mmu_cache_range(struct vm_fault *vmf, struct vm_area_struct *vma,
			    unsigned long addr, pte_t *ptep, unsigned int nr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr,
				   addr + (unsigned long)nr * PAGE_SIZE);
}
#endif

/*
 * The kernel wrote user code (copy_to_user_page(): ptrace's POKETEXT,
 * /proc/PID/mem), which kwemu does not track as it tracks its guest's own
 * stores: a ptrace breakpoint must take effect, and its removal too, even
 * in a block decoded or compiled before. A flush of the page makes every
 * CPU check its blocks there against memory before running them again, as
 * IC IVAU would. A write to a private mapping went to a page of this mm
 * alone (a forced write broke COW), so flushing this mm's CPUs is enough,
 * and nothing runs from a page that is not executable. A shared page may
 * be code at any address of any mm: flush every CPU.
 */
void flush_icache_user_page(struct vm_area_struct *vma, struct page *page,
			    unsigned long addr, int len)
{
	if (vma->vm_flags & VM_SHARED)
		flush_tlb_all();
	else if (vma->vm_flags & VM_EXEC)
		flush_tlb_range(vma, addr & PAGE_MASK, PAGE_ALIGN(addr + len));
}

/* mm teardown: never leave the emulator pointing at a freed page table. */
void kw_mm_release(struct mm_struct *mm)
{
#ifdef CONFIG_SMP
	int self = get_cpu();

	if (mm == kw_loaded_mm) {
		kw_set_pgd(wasm_kw_cpu, __pa(swapper_pg_dir));
		cpumask_clear_cpu(self, mm_cpumask(mm));
		kw_loaded_mm = &init_mm;
	}
	/* Another CPU switches away before its lazy reference goes. */
	WARN_ON_ONCE(cpumask_any(mm_cpumask(mm)) < nr_cpu_ids);
	put_cpu();
#else
	if (mm == kw_loaded_mm) {
		kw_set_pgd(wasm_kw_cpu, __pa(swapper_pg_dir));
		kw_loaded_mm = &init_mm;
	}
#endif
}
