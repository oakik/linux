// SPDX-License-Identifier: GPL-2.0
/* DEBUG ONLY, not for upstream: see include/linux/pissarro_mark.h. */
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/init.h>
#include <linux/notifier.h>
#include <linux/pissarro_mark.h>
#include <asm/early_ioremap.h>

#define RGU_BASE		0x10007000
#define RGU_MARK_REG		0x20	/* NONRST_REG */
#define MARK_MASK		0x00ff0000
#define MARK_SHIFT		16

static void __iomem *rgu;

/*
 * A copy of the stage in DRAM, readable by the next kernel after a warm
 * reset (NONRST_REG is overwritten by the preloader before Linux runs).
 * End of LK's "minirdump" reservation (0x48170000, 64 KiB, no-map), which
 * nothing touches unless a vendor kernel crash-dumps. Uncached writes.
 */
#define MARK_PHYS		0x4817fff0
#define MARK_MAGIC		0x50495353	/* "PISS" */

static void __iomem *ram_mark;
static u32 prev_magic, prev_code;
static bool prev_read;

static void mark_ram(unsigned int code)
{
	void __iomem *p = ram_mark;
	bool early = false;

	if (!p) {
		if (slab_is_available()) {
			ram_mark = ioremap(MARK_PHYS, 16);
			p = ram_mark;
		} else {
			p = early_ioremap(MARK_PHYS, 16);
			early = true;
		}
	}
	if (!p)
		return;
	if (!prev_read) {
		prev_magic = readl(p);
		prev_code = readl(p + 4);
		prev_read = true;
	}
	writel(MARK_MAGIC, p);
	writel(code, p + 4);
	if (early)
		early_iounmap(p, 16);
}

void pissarro_mark(unsigned int code)
{
	void __iomem *base = rgu;
	bool early = false;
	u32 v;

	mark_ram(code);
	if (!base) {
		if (slab_is_available()) {
			rgu = ioremap(RGU_BASE, 0x100);
			base = rgu;
		} else {
			base = early_ioremap(RGU_BASE, 0x100);
			early = true;
		}
	}
	if (!base)
		return;

	v = readl(base + RGU_MARK_REG);
	v = (v & ~MARK_MASK) | ((code << MARK_SHIFT) & MARK_MASK);
	writel(v, base + RGU_MARK_REG);
	dsb(sy);

	if (early)
		early_iounmap(base, 0x100);
}

/* Userspace milestones: echo <code> > /sys/module/pissarro_mark/parameters/mark */
static int mark_set(const char *val, const struct kernel_param *kp)
{
	unsigned int code;
	int ret = kstrtouint(val, 0, &code);

	if (ret)
		return ret;
	pissarro_mark(code);
	return 0;
}

static const struct kernel_param_ops mark_ops = {
	.set = mark_set,
};
module_param_cb(mark, &mark_ops, NULL, 0200);

/*
 * Reboot into fastboot without buttons, as MediaTek's vendor kernel does
 * for "reboot bootloader": set bit 2 ("recovery": bit 1) of the RGU
 * NONRST_REG2, which the preloader reads on the next boot, then restart.
 * Untested whether this LK honours it without the RTC flag as well.
 *   echo bootloader > /sys/module/pissarro_mark/parameters/reboot_to
 */
#define RGU_NONRST_REG2		0x24
#define NONRST2_RECOVERY	BIT(1)
#define NONRST2_BOOTLOADER	BIT(2)

static int reboot_to_set(const char *val, const struct kernel_param *kp)
{
	void __iomem *base;
	u32 bit;

	if (sysfs_streq(val, "bootloader"))
		bit = NONRST2_BOOTLOADER;
	else if (sysfs_streq(val, "recovery"))
		bit = NONRST2_RECOVERY;
	else
		return -EINVAL;

	base = ioremap(RGU_BASE, 0x100);
	if (!base)
		return -ENOMEM;
	writel(readl(base + RGU_NONRST_REG2) | bit, base + RGU_NONRST_REG2);
	pr_emerg("pissarro: rebooting to %s (NONRST_REG2=%#x)\n", val,
		 readl(base + RGU_NONRST_REG2));
	iounmap(base);
	kernel_restart(bit == NONRST2_BOOTLOADER ? "bootloader" : "recovery");
	return 0;
}

static const struct kernel_param_ops reboot_to_ops = {
	.set = reboot_to_set,
};
module_param_cb(reboot_to, &reboot_to_ops, NULL, 0200);

/*
 * kexec runs the reboot notifiers with SYS_RESTART, and the watchdog core
 * then stops the watchdog: a kexec'ed kernel that hangs early would hang
 * forever. Re-arm it after everyone else for "kexec reboot" only (normal
 * power-off must stay off, the battery guard relies on it).
 */
#define RGU_WDT_MODE		0x00
#define RGU_WDT_MODE_KEY	0x22000000
#define RGU_WDT_MODE_EN		BIT(0)
#define RGU_WDT_RST		0x08
#define RGU_WDT_RST_RELOAD	0x1971

static int pissarro_kexec_wdt(struct notifier_block *nb, unsigned long code, void *cmd)
{
	void __iomem *base;
	u32 mode;

	if (code != SYS_RESTART || !cmd || strcmp(cmd, "kexec reboot"))
		return NOTIFY_DONE;
	pissarro_mark(0x0e);	/* about to jump into the kexec'ed kernel */
	base = ioremap(RGU_BASE, 0x100);
	if (!base)
		return NOTIFY_DONE;
	mode = readl(base + RGU_WDT_MODE) & 0xffff;
	writel(mode | RGU_WDT_MODE_EN | RGU_WDT_MODE_KEY, base + RGU_WDT_MODE);
	writel(RGU_WDT_RST_RELOAD, base + RGU_WDT_RST);
	pr_emerg("pissarro: watchdog re-armed for kexec (mode %#x)\n",
		 readl(base + RGU_WDT_MODE));
	iounmap(base);
	return NOTIFY_DONE;
}

static struct notifier_block pissarro_kexec_wdt_nb = {
	.notifier_call = pissarro_kexec_wdt,
	.priority = INT_MIN,
};

static int __init pissarro_mark_init(void)
{
	void __iomem *p = ioremap(MARK_PHYS, 16);

	if (prev_magic == MARK_MAGIC)
		pr_info("pissarro: previous kernel reached stage %#x\n", prev_code);
	else
		pr_info("pissarro: no stage record from a previous kernel\n");
	/* the shim's cell (MARK_PHYS + 8) is written on every LK boot */
	if (p) {
		if (readl(p + 8) == MARK_MAGIC)
			pr_info("pissarro: shim reached stage %#x this boot\n", readl(p + 12));
		writel(0, p + 8);
		iounmap(p);
	}
	return register_reboot_notifier(&pissarro_kexec_wdt_nb);
}
late_initcall(pissarro_mark_init);
