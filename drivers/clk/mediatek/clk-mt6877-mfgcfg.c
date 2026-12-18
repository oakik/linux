// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6877 mfgcfg clock controller
 *
 * The GPU bus gate (BG3D) lives in the mfgcfg block at 0x13fbf000.
 * Register layout matches the vendor clk-mt6877-mfgcfg.c:
 *   STA 0x00, SET 0x04, CLR 0x08, bit 0.
 */

#include <dt-bindings/clock/mediatek,mt6877-clk.h>
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

/* Local binding IDs; the MFG config block is a separate clock provider. */
#define CLK_MFGCFG_NR_CLK	1

static const struct mtk_gate_regs mfgcfg_cg_regs = {
	.sta_ofs = 0x0,
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
};

static const struct mtk_gate mfgcfg_clks[] = {
	GATE_MTK(CLK_MFGCFG_BG3D, "mfgcfg_bg3d",
		 "mfg_internal2_ck", &mfgcfg_cg_regs, 0,
		 &mtk_clk_gate_ops_setclr),
};

static const struct mtk_clk_desc mfgcfg_desc = {
	.clks = mfgcfg_clks,
	.num_clks = ARRAY_SIZE(mfgcfg_clks),
	/* registers only respond with MFG_TOP (MFG1) powered */
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6877_mfgcfg[] = {
	{
		.compatible = "mediatek,mt6877-mfgcfg",
		.data = &mfgcfg_desc,
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6877_mfgcfg);

static struct platform_driver clk_mt6877_mfgcfg_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6877-mfgcfg",
		.of_match_table = of_match_clk_mt6877_mfgcfg,
	},
};
module_platform_driver(clk_mt6877_mfgcfg_drv);

MODULE_DESCRIPTION("MediaTek MT6877 mfgcfg clocks driver");
MODULE_LICENSE("GPL");
