/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/bits.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <asm/hwcap.h>
#include <asm/kw_emu.h>

/*
 * The arm64 features user space can detect: AT_HWCAP and the "Features"
 * line of /proc/cpuinfo, in HWCAP bit order (arm64's hwcap_str[]). FP and
 * ASIMD are part of what every kwemu runs (ARMv8.0-A with FP and AdvSIMD).
 * The optional ones are kwemu's KW_ISA_* features: listed only if kwemu
 * implements them (kw_set_isa) and kw.isa= leaves them on. Never listed:
 * SVE, SM3/SM4, RNG, PAC, BTI and the rest of v8.1+ that kwemu does
 * not run (OpenSSL and gcc's outline atomics pick code paths from these
 * bits).
 *
 * CPUID (HWCAP bit 11) says that EL0 may read the ID registers
 * (MIDR_EL1, MPIDR_EL1, REVIDR_EL1 and the ID_AA64* space, which Linux
 * emulates on hardware). kwemu answers those MRS itself, with Linux's EL0
 * view and ID_AA64ISAR{0,1}_EL1 built from the enabled KW_ISA_* bits
 * (.agents/a64.md), so the kernel never emulates MRS: an MRS kwemu
 * refuses is an illegal instruction, SIGILL. Set KW_HWCAP_CPUID to 0 for a
 * kwemu that does not answer them.
 */
#define KW_HWCAP_CPUID	1

struct kw_isa_ext {
	const char *name;
	unsigned long hwcap;
	u64 kw;		/* KW_ISA_* bit; 0 for one that is always there */
	const char *alias;	/* another name kw.isa= takes */
};

/* In HWCAP bit order, as the Features line lists them. */
static const struct kw_isa_ext kw_isa_exts[] = {
	{ "fp",		HWCAP_FP,	0 },
	{ "asimd",	HWCAP_ASIMD,	0 },
	{ "aes",	HWCAP_AES,	KW_ISA_AES },
	{ "pmull",	HWCAP_PMULL,	KW_ISA_PMULL },
	{ "sha1",	HWCAP_SHA1,	KW_ISA_SHA1 },
	{ "sha2",	HWCAP_SHA2,	KW_ISA_SHA2 },
	{ "crc32",	HWCAP_CRC32,	KW_ISA_CRC32 },
	{ "atomics",	HWCAP_ATOMICS,	KW_ISA_LSE,	"lse" },
	{ "cpuid",	HWCAP_CPUID,	0 },	/* only if KW_HWCAP_CPUID */
	{ "jscvt",	HWCAP_JSCVT,	KW_ISA_JSCVT },
	{ "sha3",	HWCAP_SHA3,	KW_ISA_SHA3 },
	{ "asimddp",	HWCAP_ASIMDDP,	KW_ISA_DOTPROD,	"dotprod" },
	{ "sha512",	HWCAP_SHA512,	KW_ISA_SHA512 },
};

/* The KW_ISA_* features the command line leaves on (all of them). */
static u64 kw_isa_want __initdata = ~(u64)0;
/* What user space sees; the defaults are ARMv8.0-A with FP and AdvSIMD. */
static char kw_isa_str[128] __ro_after_init = "fp asimd";
unsigned long kw_elf_hwcap __ro_after_init = HWCAP_FP | HWCAP_ASIMD;
static u64 kw_isa_got __ro_after_init;

u64 kw_isa_enabled(void)
{
	return kw_isa_got;
}

/*
 * kw.isa=LIST: a comma-separated list applied from left to right. "armv8"
 * turns every optional feature off (ARMv8.0-A with FP and AdvSIMD only),
 * "-feat" turns one off, "+feat" (or "feat") turns one back on if kwemu
 * implements it; the names are those of the Features line (aes, pmull,
 * sha1, sha2, crc32, atomics, jscvt, sha3, asimddp, sha512; "lse" is atomics
 * and "dotprod" asimddp too). For example
 * kw.isa=armv8, kw.isa=-pmull, kw.isa=-lse or kw.isa=armv8,+crc32.
 * kwemu runs SHA512 only together with SHA2 (kw_set_isa drops it
 * otherwise), so -sha2 turns both off.
 */
static int __init kw_isa_param(char *arg)
{
	char *tok;

	if (!arg)
		return -EINVAL;
	while ((tok = strsep(&arg, ",")) != NULL) {
		bool on = true;
		int i;

		if (!*tok)
			continue;
		if (!strcmp(tok, "armv8")) {
			kw_isa_want = 0;
			continue;
		}
		if (*tok == '-' || *tok == '+')
			on = *tok++ == '+';
		for (i = 0; i < ARRAY_SIZE(kw_isa_exts); i++)
			if (!strcmp(tok, kw_isa_exts[i].name) ||
			    (kw_isa_exts[i].alias && !strcmp(tok, kw_isa_exts[i].alias)))
				break;
		if (i == ARRAY_SIZE(kw_isa_exts) || !kw_isa_exts[i].kw) {
			pr_warn("kw.isa: ignoring '%s'\n", tok);
			continue;
		}
		if (on)
			kw_isa_want |= kw_isa_exts[i].kw;
		else
			kw_isa_want &= ~kw_isa_exts[i].kw;
	}
	return 0;
}
early_param("kw.isa", kw_isa_param);

/* Called once at boot, after kw_cpu_init and before any user code runs. */
void __init kw_isa_init(struct kw_cpu *cpu)
{
	char *p = kw_isa_str, *end = kw_isa_str + sizeof(kw_isa_str);
	unsigned long hwcap = 0;
	u64 got;
	int i;

	got = kw_set_isa(cpu, kw_isa_want);
	kw_isa_got = got;

	*p = 0;
	for (i = 0; i < ARRAY_SIZE(kw_isa_exts); i++) {
		const struct kw_isa_ext *e = &kw_isa_exts[i];

		if (e->kw & ~got)
			continue;
		if (e->hwcap == HWCAP_CPUID && !KW_HWCAP_CPUID)
			continue;
		hwcap |= e->hwcap;
		p += scnprintf(p, end - p, "%s%s", p == kw_isa_str ? "" : " ",
			       e->name);
	}
	kw_elf_hwcap = hwcap;
	pr_info("kwemu: features %s (kwemu implements %#llx, enabled %#llx)\n",
		kw_isa_str, kw_isa_supported(), got);
}

#ifdef CONFIG_PROC_FS

/*
 * MIDR_EL1 as kwemu answers MRS (src/a64/branch.zig): implementer 0, so
 * nothing picks code for a particular core.
 */
#define KW_MIDR	0x000f0000U

static void *c_start(struct seq_file *m, loff_t *pos)
{
	if (*pos == nr_cpu_ids)
		return NULL;

	*pos = cpumask_next(*pos - 1, cpu_online_mask);
	if ((*pos) < nr_cpu_ids)
		return (void *)(uintptr_t)(1 + *pos);
	return NULL;
}

static void *c_next(struct seq_file *m, void *v, loff_t *pos)
{
	(*pos)++;
	return c_start(m, pos);
}

static void c_stop(struct seq_file *m, void *v)
{
}

static int c_show(struct seq_file *m, void *v)
{
	unsigned long cpu_id = (unsigned long)v - 1;

	/* arm64's format (arch/arm64/kernel/cpuinfo.c), for kwemu's MIDR_EL1. */
	seq_printf(m, "processor\t: %lu\n", cpu_id);
	seq_printf(m, "BogoMIPS\t: %lu.%02lu\n",
		   loops_per_jiffy / (500000UL / HZ),
		   loops_per_jiffy / (5000UL / HZ) % 100);
	seq_printf(m, "Features\t: %s\n", kw_isa_str);
	seq_printf(m, "CPU implementer\t: 0x%02x\n", (KW_MIDR >> 24) & 0xff);
	seq_puts(m, "CPU architecture: 8\n");
	seq_printf(m, "CPU variant\t: 0x%x\n", (KW_MIDR >> 20) & 0xf);
	seq_printf(m, "CPU part\t: 0x%03x\n", (KW_MIDR >> 4) & 0xfff);
	seq_printf(m, "CPU revision\t: %d\n\n", KW_MIDR & 0xf);

	return 0;
}

const struct seq_operations cpuinfo_op = {
	.start	= c_start,
	.next	= c_next,
	.stop	= c_stop,
	.show	= c_show,
};

#endif /* CONFIG_PROC_FS */
