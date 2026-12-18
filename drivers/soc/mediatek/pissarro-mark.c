// SPDX-License-Identifier: GPL-2.0
/* DEBUG ONLY, not for upstream: see include/linux/pissarro_mark.h. */
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/init.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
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
 * Our own no-map reservation (mt6877-lk.dtsi); LK clears its "minirdump"
 * area, which we used first. Uncached writes.
 */
#define MARK_PHYS		0x4f000000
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

static int pissarro_rtc_mark_fastboot(void);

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

	if (bit == NONRST2_BOOTLOADER)
		pissarro_rtc_mark_fastboot();	/* what LK actually checks */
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

/*
 * PMIC (MT6359P) access through the PMIC wrapper's regmap, for bring-up:
 *  - read-only peek:  echo 0x5b4 > /sys/module/pissarro_mark/parameters/pmic_read
 *  - RTC fastboot flag for reboot_to=bootloader (what the vendor's
 *    rtc_mark_fast() does): RTC_PDN1 bit 13, committed with WRTGR.
 */
#define MT6359_HWCID		0x0008
#define MT6359_RTC_BBPU		0x0588
#define MT6359_RTC_BBPU_CBUSY	BIT(6)
#define MT6359_RTC_PDN1		0x05b4
#define MT6359_RTC_PDN1_FASTBOOT BIT(13)
#define MT6359_RTC_WRTGR	0x05c2

static struct regmap *pissarro_pmic(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct regmap *map = NULL;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-pwrap");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return NULL;
	map = dev_get_regmap(&pdev->dev, NULL);
	put_device(&pdev->dev);
	return map;
}

static int pmic_read_set(const char *val, const struct kernel_param *kp)
{
	struct regmap *map = pissarro_pmic();
	unsigned int adr, v;
	int ret;

	ret = kstrtouint(val, 0, &adr);
	if (ret)
		return ret;
	if (!map)
		return -ENODEV;
	ret = regmap_read(map, adr, &v);
	pr_info("pissarro: pmic[%#06x] = %#06x (ret %d)\n", adr, v, ret);
	return ret;
}

static const struct kernel_param_ops pmic_read_ops = {
	.set = pmic_read_set,
};
module_param_cb(pmic_read, &pmic_read_ops, NULL, 0200);

static int pissarro_rtc_mark_fastboot(void)
{
	struct regmap *map = pissarro_pmic();
	unsigned int v;
	int ret;

	if (!map)
		return -ENODEV;
	ret = regmap_update_bits(map, MT6359_RTC_PDN1, MT6359_RTC_PDN1_FASTBOOT,
				 MT6359_RTC_PDN1_FASTBOOT);
	if (!ret)
		ret = regmap_write(map, MT6359_RTC_WRTGR, 1);
	if (!ret)
		ret = regmap_read_poll_timeout(map, MT6359_RTC_BBPU, v,
					       !(v & MT6359_RTC_BBPU_CBUSY),
					       100, 100000);
	regmap_read(map, MT6359_RTC_PDN1, &v);
	pr_emerg("pissarro: RTC fastboot flag: ret %d, RTC_PDN1 %#x\n", ret, v);
	return ret;
}

static int __init pissarro_pmic_report(void)
{
	struct regmap *map = pissarro_pmic();
	unsigned int id = 0, pdn1 = 0;

	if (!map) {
		pr_info("pissarro: no PMIC regmap\n");
		return 0;
	}
	regmap_read(map, MT6359_HWCID, &id);
	regmap_read(map, MT6359_RTC_PDN1, &pdn1);
	pr_info("pissarro: PMIC HWCID %#06x, RTC_PDN1 %#06x\n", id, pdn1);
	return 0;
}
late_initcall_sync(pissarro_pmic_report);

/*
 * Check one clock's hardware state, logging the name first (to the ramoops
 * console), so a bus hang points at the culprit after the watchdog reset:
 *   echo <clk name> > /sys/module/pissarro_mark/parameters/clk_probe
 */
static int clk_probe_set(const char *val, const struct kernel_param *kp)
{
	char name[64];
	struct clk_hw *hw;
	struct clk *clk;

	strscpy(name, val, sizeof(name));
	strim(name);
	clk = __clk_lookup(name);
	if (!clk)
		return -ENOENT;
	hw = __clk_get_hw(clk);
	pr_emerg("pissarro: clk_probe %s ...\n", name);
	pr_emerg("pissarro: clk_probe %s prepared=%d enabled=%d rate=%lu\n",
		 name, clk_hw_is_prepared(hw), clk_hw_is_enabled(hw),
		 clk_hw_get_rate(hw));
	return 0;
}

static const struct kernel_param_ops clk_probe_ops = {
	.set = clk_probe_set,
};
module_param_cb(clk_probe, &clk_probe_ops, NULL, 0200);

/* echo <clk name> > .../clk_on: clk_prepare_enable() it (bring-up tests) */
static int clk_on_set(const char *val, const struct kernel_param *kp)
{
	char name[64];
	struct clk *clk;
	int ret;

	strscpy(name, val, sizeof(name));
	strim(name);
	clk = __clk_lookup(name);
	if (!clk)
		return -ENOENT;
	ret = clk_prepare_enable(clk);
	pr_emerg("pissarro: clk_on %s: %d\n", name, ret);
	return ret;
}

static const struct kernel_param_ops clk_on_ops = {
	.set = clk_on_set,
};
module_param_cb(clk_on, &clk_on_ops, NULL, 0200);

/*
 * Dead-man switch for bring-up without UART: with pissarro_mark.deadman=<s>
 * on the command line, reboot into fastboot after <s> seconds unless the
 * booted system writes 1 to .../parameters/deadman_cancel once it is
 * reachable (USB gadget configured, sshd up). A mainline that boots but is
 * unreachable then recovers without anyone touching the phone.
 */
static unsigned int deadman;
module_param(deadman, uint, 0444);
MODULE_PARM_DESC(deadman, "seconds until reboot into fastboot unless cancelled");

static void deadman_fire(struct work_struct *work)
{
	pr_emerg("pissarro: dead-man switch: not cancelled after %u s\n", deadman);
	reboot_to_set("bootloader", NULL);
}
static DECLARE_DELAYED_WORK(deadman_work, deadman_fire);

static int deadman_cancel_set(const char *val, const struct kernel_param *kp)
{
	if (cancel_delayed_work_sync(&deadman_work))
		pr_info("pissarro: dead-man switch cancelled\n");
	return 0;
}

static const struct kernel_param_ops deadman_cancel_ops = {
	.set = deadman_cancel_set,
};
module_param_cb(deadman_cancel, &deadman_cancel_ops, NULL, 0200);

static int __init pissarro_deadman_init(void)
{
	if (deadman) {
		pr_info("pissarro: dead-man switch armed: fastboot in %u s\n", deadman);
		schedule_delayed_work(&deadman_work, secs_to_jiffies(deadman));
	}
	return 0;
}
late_initcall(pissarro_deadman_init);

/*
 * "reboot bootloader" (any clean reboot with that argument, e.g. systemd's
 * "systemctl reboot --reboot-argument=bootloader"): set the flags LK checks,
 * as the vendor kernel does.
 */
static int pissarro_reboot_mode(struct notifier_block *nb, unsigned long code,
				void *cmd)
{
	void __iomem *base;

	if (code != SYS_RESTART || !cmd || strcmp(cmd, "bootloader"))
		return NOTIFY_DONE;
	pissarro_rtc_mark_fastboot();
	base = ioremap(RGU_BASE, 0x100);
	if (base) {
		writel(readl(base + RGU_NONRST_REG2) | NONRST2_BOOTLOADER,
		       base + RGU_NONRST_REG2);
		iounmap(base);
	}
	return NOTIFY_DONE;
}

static struct notifier_block pissarro_reboot_mode_nb = {
	.notifier_call = pissarro_reboot_mode,
};

static int __init pissarro_reboot_mode_init(void)
{
	return register_reboot_notifier(&pissarro_reboot_mode_nb);
}
late_initcall(pissarro_reboot_mode_init);
