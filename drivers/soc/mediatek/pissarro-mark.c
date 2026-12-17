// SPDX-License-Identifier: GPL-2.0
/* DEBUG ONLY, not for upstream: see include/linux/pissarro_mark.h. */
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/pissarro_mark.h>
#include <asm/early_ioremap.h>

#define RGU_BASE		0x10007000
#define RGU_MARK_REG		0x20	/* NONRST_REG */
#define MARK_MASK		0x00ff0000
#define MARK_SHIFT		16

static void __iomem *rgu;

void pissarro_mark(unsigned int code)
{
	void __iomem *base = rgu;
	bool early = false;
	u32 v;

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
