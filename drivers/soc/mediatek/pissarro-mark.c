// SPDX-License-Identifier: GPL-2.0
/* DEBUG ONLY, not for upstream: see include/linux/pissarro_mark.h. */
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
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
