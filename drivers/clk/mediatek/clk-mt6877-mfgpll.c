// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6877 GPU PLLs (MFGPLL1, MFGPLL4), "mfg_ao" block at 0x13fa0000.
 *
 * The block is only reachable while the GPU power domains are up, so the
 * device is runtime-PM managed and the clock core resumes it around register
 * access and keeps it resumed while a PLL is prepared.
 *
 * Register layout from the vendor gpufreq driver (mt6877/mtk_gpufreq_plat.c):
 * CON0 bit 0 enable, CON1 [26:24] post divider and [21:0] PCW with the PCW
 * change bit at 31, CON3 power/isolation.
 */

#include <dt-bindings/clock/mediatek,mt6877-clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include "clk-mtk.h"
#include "clk-pll.h"

#define MFGPLL1_CON0	0x08
#define MFGPLL1_CON1	0x0c
#define MFGPLL1_CON3	0x14
#define MFGPLL4_CON0	0x38
#define MFGPLL4_CON1	0x3c
#define MFGPLL4_CON3	0x44

#define MT6877_MFGPLL_FMAX	(3800UL * MHZ)
#define MT6877_MFGPLL_FMIN	(1500UL * MHZ)

#define MFGPLL(_id, _name, _con0, _con1, _con3) {	\
		.id = _id,				\
		.name = _name,				\
		.reg = _con0,				\
		.en_reg = _con0,			\
		.en_mask = BIT(0),			\
		.pwr_reg = _con3,			\
		.fmax = MT6877_MFGPLL_FMAX,		\
		.fmin = MT6877_MFGPLL_FMIN,		\
		.pd_reg = _con1,			\
		.pd_shift = 24,				\
		.pcw_reg = _con1,			\
		.pcw_shift = 0,				\
		.pcwbits = 22,				\
		.pcwibits = 8,				\
	}

static const struct mtk_pll_data mfg_plls[] = {
	MFGPLL(CLK_MFG_AO_MFGPLL1, "mfg_ao_mfgpll1",
	       MFGPLL1_CON0, MFGPLL1_CON1, MFGPLL1_CON3),
	MFGPLL(CLK_MFG_AO_MFGPLL4, "mfg_ao_mfgpll4",
	       MFGPLL4_CON0, MFGPLL4_CON1, MFGPLL4_CON3),
};

/*
 * The rate settings may not survive the power domain going off, and the clock
 * core would not notice: keep them here. The PLLs are stopped in both
 * callbacks, the clock core holds the device while one is prepared.
 */
static const u16 mfgpll_rate_regs[] = { MFGPLL1_CON1, MFGPLL4_CON1 };
#define MFGPLL_PCW_CHG	BIT(31)

struct mfgpll_priv {
	struct clk_hw_onecell_data *clk_data;
	void __iomem *base;
	u32 rate[ARRAY_SIZE(mfgpll_rate_regs)];
	bool saved;
};

static int clk_mt6877_mfgpll_suspend(struct device *dev)
{
	struct mfgpll_priv *priv = dev_get_drvdata(dev);
	unsigned int i;

	if (!priv)
		return 0;

	for (i = 0; i < ARRAY_SIZE(mfgpll_rate_regs); i++)
		priv->rate[i] = readl(priv->base + mfgpll_rate_regs[i]);
	priv->saved = true;

	return 0;
}

static int clk_mt6877_mfgpll_resume(struct device *dev)
{
	struct mfgpll_priv *priv = dev_get_drvdata(dev);
	unsigned int i;
	u32 val;

	if (!priv || !priv->saved)
		return 0;

	for (i = 0; i < ARRAY_SIZE(mfgpll_rate_regs); i++) {
		val = readl(priv->base + mfgpll_rate_regs[i]);
		if (!((val ^ priv->rate[i]) & ~MFGPLL_PCW_CHG))
			continue;
		dev_dbg(dev, "%#x: lost %#x, now %#x\n", mfgpll_rate_regs[i],
			priv->rate[i], val);
		writel(priv->rate[i] | MFGPLL_PCW_CHG,
		       priv->base + mfgpll_rate_regs[i]);
	}

	return 0;
}

static const struct dev_pm_ops clk_mt6877_mfgpll_pm_ops = {
	RUNTIME_PM_OPS(clk_mt6877_mfgpll_suspend, clk_mt6877_mfgpll_resume, NULL)
};

static int clk_mt6877_mfgpll_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *clk_data;
	struct mfgpll_priv *priv;
	int r;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->base = devm_of_iomap(dev, dev->of_node, 0, NULL);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	r = devm_pm_runtime_enable(dev);
	if (r)
		return r;

	clk_data = mtk_alloc_clk_data(CLK_MFG_AO_NR_CLK);
	if (!clk_data)
		return -ENOMEM;

	r = mtk_clk_register_plls(dev, mfg_plls, ARRAY_SIZE(mfg_plls), clk_data);
	if (r)
		goto free_clk_data;

	r = of_clk_add_hw_provider(dev->of_node, of_clk_hw_onecell_get, clk_data);
	if (r)
		goto unregister_plls;

	priv->clk_data = clk_data;
	platform_set_drvdata(pdev, priv);
	return 0;

unregister_plls:
	mtk_clk_unregister_plls(mfg_plls, ARRAY_SIZE(mfg_plls), clk_data);
free_clk_data:
	mtk_free_clk_data(clk_data);
	return r;
}

static void clk_mt6877_mfgpll_remove(struct platform_device *pdev)
{
	struct mfgpll_priv *priv = platform_get_drvdata(pdev);
	struct clk_hw_onecell_data *clk_data = priv->clk_data;

	of_clk_del_provider(pdev->dev.of_node);
	mtk_clk_unregister_plls(mfg_plls, ARRAY_SIZE(mfg_plls), clk_data);
	mtk_free_clk_data(clk_data);
}

static const struct of_device_id of_match_clk_mt6877_mfgpll[] = {
	{ .compatible = "mediatek,mt6877-mfgpll" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6877_mfgpll);

static struct platform_driver clk_mt6877_mfgpll_drv = {
	.probe = clk_mt6877_mfgpll_probe,
	.remove = clk_mt6877_mfgpll_remove,
	.driver = {
		.name = "clk-mt6877-mfgpll",
		.of_match_table = of_match_clk_mt6877_mfgpll,
		.pm = pm_ptr(&clk_mt6877_mfgpll_pm_ops),
	},
};
module_platform_driver(clk_mt6877_mfgpll_drv);

MODULE_DESCRIPTION("MediaTek MT6877 GPU PLL clock driver");
MODULE_LICENSE("GPL");
