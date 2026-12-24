// SPDX-License-Identifier: GPL-2.0-only
/*
 * CPU frequency scaling for MediaTek SoCs with "hybrid" CPU DVFS (MT6877).
 *
 * The preloader loads and starts the MCUPM co-processor firmware. Linux
 * publishes the per-cluster OPP tables in the CPU DVFS SRAM (CSRAM), starts
 * the firmware's DVFS with two mailbox messages and then requests an OPP
 * index per cluster by writing it to CSRAM. MCUPM sets the PLLs, the
 * Vproc/Vsram voltages (MT6359P VPROC1/2, VSRAM_PROC1/2) and the CCI
 * frequency, which follows the two CPU clusters through a map table.
 *
 * Tables, CSRAM layout and the mailbox protocol follow the vendor kernel:
 * drivers/misc/mediatek/base/power/cpufreq_v1 (hybrid mode) and the
 * tinysys mailbox/IPI drivers. Only the speed bin whose table was checked
 * on hardware is accepted.
 */

#include <linux/bits.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>

#define NR_OPP			16
#define NR_CPU_CLUSTERS		2	/* LL (Cortex-A55), L (Cortex-A78) */
#define NR_TBL_CLUSTERS		3	/* + CCI */

/* CSRAM layout (offsets in bytes) */
#define CSRAM_SIZE		0x1400
#define CSRAM_TBL		0x0010
#define CSRAM_TBL_END		0x0250
#define CSRAM_TBL_STRIDE	36	/* words per cluster */
#define CSRAM_DATA		0x02a0
#define CSRAM_SCHED_DIS		0x02bc
#define CSRAM_PPM_LIMIT		0x0320
#define CSRAM_CUR_FREQ		0x0354
#define CSRAM_TARGET		0x037c	/* vendor: OFFS_WFI_S */
#define CSRAM_CCI_TBL		0x0fa0
#define CSRAM_HAS_ADVISE	0x1218
#define CSRAM_CLUSTER_ONOFF	0x1224

#define REPO_GUARD0		0x55aa55aa
#define REPO_GUARD1		0xaa55aa55
#define CLUSTER_ON		0x43434f4e
#define NO_ADVISE		0x4e4f4144

/* Mailbox control registers, shared by all MCUPM mailboxes */
#define MBOX_SEND_STA		0x00
#define MBOX_SET		0x04
#define MBOX_RECV_STA		0x10
#define MBOX_CLR		0x18
/* CPU DVFS channel: mailbox 1, pin 1; reply 20 slots into the mailbox */
#define MBOX_PIN		BIT(1)
#define MBOX_REPLY		(20 * 4)
#define MBOX_TIMEOUT_US		2000000

#define IPI_DVFS_INIT_PTBL	0
#define IPI_DVFS_INIT		1

struct mcupm_opp {
	u16 mhz;
	u16 vproc;	/* units of 6.25 mV */
	u8 posdiv;
	u8 clkdiv;
};

struct mcupm_soc_data {
	u32 speed_bin;		/* devinfo word 7, bits 3:0 */
	u32 cpu_level;		/* argument of IPI_DVFS_INIT */
	const struct mcupm_opp (*opp)[NR_OPP];
	const u8 (*cci_map)[NR_OPP];
	unsigned int cci_map_rows;
	/* highest OPP (lowest index) allowed per CPU cluster */
	unsigned int max_opp[NR_CPU_CLUSTERS];
};

struct mcupm_cpufreq {
	struct device *dev;
	void __iomem *csram;
	void __iomem *mbox;
	void __iomem *mbox_ctrl;
	const struct mcupm_soc_data *soc;
	/* Vproc steps written to CSRAM: the table or per-board values */
	u16 vproc[NR_TBL_CLUSTERS][NR_OPP];
	struct cpufreq_frequency_table table[NR_CPU_CLUSTERS][NR_OPP + 1];
};

/*
 * MT6877, CPU level 2 ("B25G"): MT6833_B25GTbl and CCI_B25GTbl in the
 * vendor mtk_cpufreq_opp_pv_table.h. MHz, Vproc step, post divider,
 * clock divider.
 */
static const struct mcupm_opp mt6877_b25g_opp[NR_TBL_CLUSTERS][NR_OPP] = {
	{	/* LL: 6x Cortex-A55 */
		{ 2000, 160, 1, 1 }, { 1903, 155, 1, 1 }, { 1800, 148, 1, 1 },
		{ 1703, 143, 1, 1 }, { 1600, 136, 1, 1 }, { 1503, 133, 2, 1 },
		{ 1407, 130, 2, 1 }, { 1310, 127, 2, 1 }, { 1260, 125, 2, 1 },
		{ 1150, 121, 2, 1 }, { 1053, 118, 2, 1 }, {  980, 116, 2, 1 },
		{  900, 113, 2, 1 }, {  740, 108, 4, 1 }, {  650, 104, 4, 1 },
		{  500, 104, 4, 1 },
	}, {	/* L: 2x Cortex-A78 */
		{ 2500, 168, 1, 1 }, { 2400, 160, 1, 1 }, { 2275, 152, 1, 1 },
		{ 2150, 144, 1, 1 }, { 2000, 142, 1, 1 }, { 1900, 140, 1, 1 },
		{ 1800, 139, 1, 1 }, { 1660, 136, 1, 1 }, { 1540, 133, 2, 1 },
		{ 1430, 129, 2, 1 }, { 1300, 125, 2, 1 }, { 1140, 120, 2, 1 },
		{ 1040, 117, 2, 1 }, {  910, 113, 2, 1 }, {  740, 107, 4, 1 },
		{  650, 104, 4, 1 },
	}, {	/* CCI */
		{ 1700, 160, 1, 1 }, { 1621, 155, 1, 1 }, { 1542, 150, 2, 1 },
		{ 1440, 143, 2, 1 }, { 1350, 136, 2, 1 }, { 1271, 133, 2, 1 },
		{ 1120, 128, 2, 1 }, { 1041, 125, 2, 1 }, {  962, 122, 2, 1 },
		{  900, 119, 2, 1 }, {  840, 117, 2, 1 }, {  740, 113, 4, 1 },
		{  661, 110, 4, 1 }, {  600, 108, 4, 1 }, {  560, 106, 4, 1 },
		{  520, 104, 4, 1 },
	},
};

static const u8 mt6877_b25g_cci_map[2 * NR_OPP][NR_OPP] = {
	/* normal CCI map */
	{ 5, 5, 6, 7, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 },
	{ 5, 5, 6, 7, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 },
	{ 5, 5, 6, 7, 8, 8, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 10, 10, 10, 10, 10, 10, 10, 10 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 10, 10, 10, 10, 10, 10, 10, 10 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 11, 11, 11, 11, 11, 11 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 11, 11, 11, 11, 11, 11 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 12, 12, 12, 12, 12 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 13, 13, 13, 13, 13 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 14, 14, 14, 14 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 5, 5, 6, 7, 8, 8, 9, 10, 11, 11, 12, 14, 15, 15, 15, 15 },
	/* second CCI map */
	{ 0, 0, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3 },
	{ 0, 0, 1, 2, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 },
	{ 0, 0, 1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 7, 7, 7, 7, 7, 7, 7, 7 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 8, 8, 8, 8, 8, 8 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 9, 9, 9, 9, 9 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 13, 13, 13, 13, 13 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 14, 14, 14, 14 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
	{ 0, 0, 1, 2, 3, 4, 5, 6, 11, 11, 12, 14, 15, 15, 15, 15 },
};

static const struct mcupm_soc_data mt6877_data = {
	.speed_bin = 2,
	.cpu_level = 2,
	.opp = mt6877_b25g_opp,
	.cci_map = mt6877_b25g_cci_map,
	.cci_map_rows = ARRAY_SIZE(mt6877_b25g_cci_map),
	/* full table; thermal zones throttle the big cluster from 75 C */
	.max_opp = { 0, 0 },
};

#define VPROC_STEP_UV		6250
#define VPROC_MIN_UV		550000

/*
 * Per-board voltages, "mediatek,calibrated-microvolt": NR_TBL_CLUSTERS x
 * NR_OPP values (LL, L, CCI; highest OPP first), e.g. the vendor EEM
 * results for this chip plus a margin. Every value must lie between
 * VPROC_MIN_UV and the signed-off table voltage; otherwise the table is
 * used unchanged.
 */
static void mcupm_init_vproc(struct mcupm_cpufreq *priv)
{
	const struct mcupm_soc_data *soc = priv->soc;
	u32 uv[NR_TBL_CLUSTERS * NR_OPP];
	unsigned int c, i, steps;
	int ret;

	for (c = 0; c < NR_TBL_CLUSTERS; c++)
		for (i = 0; i < NR_OPP; i++)
			priv->vproc[c][i] = soc->opp[c][i].vproc;

	ret = of_property_read_u32_array(priv->dev->of_node,
					 "mediatek,calibrated-microvolt",
					 uv, ARRAY_SIZE(uv));
	if (ret == -EINVAL)
		return;
	if (ret) {
		dev_warn(priv->dev, "bad calibrated-microvolt (%d), using the table\n", ret);
		return;
	}

	for (c = 0; c < NR_TBL_CLUSTERS; c++) {
		for (i = 0; i < NR_OPP; i++) {
			u32 v = uv[c * NR_OPP + i];

			steps = DIV_ROUND_UP(v, VPROC_STEP_UV);
			if (v < VPROC_MIN_UV || steps > soc->opp[c][i].vproc) {
				dev_warn(priv->dev,
					 "calibrated %u uV out of range (cluster %u OPP %u), using the table\n",
					 v, c, i);
				goto table;
			}
		}
	}

	for (c = 0; c < NR_TBL_CLUSTERS; c++)
		for (i = 0; i < NR_OPP; i++)
			priv->vproc[c][i] = DIV_ROUND_UP(uv[c * NR_OPP + i],
							 VPROC_STEP_UV);
	dev_info(priv->dev, "using calibrated voltages (top OPP %u/%u/%u uV)\n",
		 priv->vproc[0][0] * VPROC_STEP_UV, priv->vproc[1][0] * VPROC_STEP_UV,
		 priv->vproc[2][0] * VPROC_STEP_UV);
	return;

table:
	for (c = 0; c < NR_TBL_CLUSTERS; c++)
		for (i = 0; i < NR_OPP; i++)
			priv->vproc[c][i] = soc->opp[c][i].vproc;
}

/* The bootloader's copy of the eFuse words: { u32 size; u32 data[size]; } */
static int mcupm_read_devinfo(unsigned int index, u32 *val)
{
	struct device_node *chosen;
	const u8 *prop;
	int len, ret = -ENODEV;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;

	prop = of_get_property(chosen, "atag,devinfo", &len);
	if (prop && len >= 4 && get_unaligned_le32(prop) > index &&
	    len >= 4 * (index + 2)) {
		*val = get_unaligned_le32(prop + 4 * (index + 1));
		ret = 0;
	}
	of_node_put(chosen);
	return ret;
}

static int mcupm_dvfs_cmd(struct mcupm_cpufreq *priv, u32 cmd, u32 arg)
{
	u32 msg[4] = { cmd, arg, 0, 0 };
	u32 sta;
	int i, ret;

	ret = readl_poll_timeout(priv->mbox_ctrl + MBOX_SEND_STA, sta,
				 !(sta & MBOX_PIN), 10, MBOX_TIMEOUT_US);
	if (ret) {
		dev_err(priv->dev, "mailbox busy before command %u\n", cmd);
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(msg); i++)
		writel(msg[i], priv->mbox + 4 * i);
	wmb();	/* message in SRAM before the doorbell */
	writel(MBOX_PIN, priv->mbox_ctrl + MBOX_SET);

	ret = readl_poll_timeout(priv->mbox_ctrl + MBOX_RECV_STA, sta,
				 sta & MBOX_PIN, 10, MBOX_TIMEOUT_US);
	if (ret) {
		dev_err(priv->dev, "no reply to command %u (send 0x%x recv 0x%x)\n",
			cmd, readl(priv->mbox_ctrl + MBOX_SEND_STA),
			readl(priv->mbox_ctrl + MBOX_RECV_STA));
		return ret;
	}
	writel(MBOX_PIN, priv->mbox_ctrl + MBOX_CLR);

	dev_dbg(priv->dev, "command %u reply %08x %08x %08x %08x\n", cmd,
		readl(priv->mbox + MBOX_REPLY), readl(priv->mbox + MBOX_REPLY + 4),
		readl(priv->mbox + MBOX_REPLY + 8),
		readl(priv->mbox + MBOX_REPLY + 12));
	return 0;
}

static int mcupm_wait_opp(struct mcupm_cpufreq *priv, unsigned int cluster,
			  u32 opp)
{
	u32 cur;

	return readl_poll_timeout(priv->csram + CSRAM_CUR_FREQ + 4 * cluster,
				  cur, cur == opp, 100, 200000);
}

static void mcupm_fill_csram(struct mcupm_cpufreq *priv)
{
	const struct mcupm_soc_data *soc = priv->soc;
	void __iomem *tbl = priv->csram + CSRAM_TBL;
	unsigned int c, i, j;

	/* header guards; vendor debug repository cleared */
	writel(REPO_GUARD0, priv->csram + 0x0);
	writel(REPO_GUARD1, priv->csram + 0x4);
	writel(REPO_GUARD0, priv->csram + 0x8);
	writel(REPO_GUARD1, priv->csram + 0xc);
	memset_io(priv->csram + CSRAM_DATA, 0, CSRAM_SIZE - CSRAM_DATA);
	writel(REPO_GUARD0, priv->csram + CSRAM_DATA);

	/* full OPP range allowed: limit = index 0, base = lowest OPP */
	for (c = 0; c < NR_CPU_CLUSTERS; c++) {
		/* firmware clamp: limit (highest OPP) << 16 | base (lowest) */
		writel(soc->max_opp[c] << 16 | (NR_OPP - 1),
		       priv->csram + CSRAM_PPM_LIMIT + 4 * c);
		writel(NO_ADVISE, priv->csram + CSRAM_HAS_ADVISE + 4 * c);
	}

	/* per cluster: 16 x (Vproc << 16 | MHz), 16 x (clkdiv << 16 | posdiv) */
	memset_io(tbl, 0, CSRAM_TBL_END - CSRAM_TBL);
	for (c = 0; c < NR_TBL_CLUSTERS; c++) {
		void __iomem *t = tbl + 4 * CSRAM_TBL_STRIDE * c;

		for (i = 0; i < NR_OPP; i++) {
			const struct mcupm_opp *o = &soc->opp[c][i];

			writel((priv->vproc[c][i] & 0xfff) << 16 | o->mhz, t + 4 * i);
			writel(o->clkdiv << 16 | o->posdiv, t + 4 * (NR_OPP + i));
		}
	}
	for (c = 0; c <= NR_TBL_CLUSTERS; c++)
		writel(0xffffffff, tbl + 4 * (CSRAM_TBL_STRIDE * c + 2 * NR_OPP));

	for (i = 0; i < soc->cci_map_rows; i++)
		for (j = 0; j < NR_OPP; j++)
			writeb(soc->cci_map[i][j],
			       priv->csram + CSRAM_CCI_TBL + i * NR_OPP + j);
	mb();	/* tables in CSRAM before MCUPM reads them */
}

static int mcupm_cpufreq_target_index(struct cpufreq_policy *policy,
				      unsigned int index)
{
	struct mcupm_cpufreq *priv = cpufreq_get_driver_data();
	unsigned long cluster = (unsigned long)policy->driver_data;

	writel_relaxed(index, priv->csram + CSRAM_TARGET + 4 * cluster);
	return 0;
}

static unsigned int mcupm_cpufreq_fast_switch(struct cpufreq_policy *policy,
					      unsigned int target_freq)
{
	unsigned int index = cpufreq_table_find_index_dl(policy, target_freq,
							 false);

	mcupm_cpufreq_target_index(policy, index);
	return policy->freq_table[index].frequency;
}

static unsigned int mcupm_cpufreq_get(unsigned int cpu)
{
	struct mcupm_cpufreq *priv = cpufreq_get_driver_data();
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	unsigned long cluster;
	u32 index;

	if (!policy)
		return 0;

	cluster = (unsigned long)policy->driver_data;
	index = readl_relaxed(priv->csram + CSRAM_CUR_FREQ + 4 * cluster);
	if (index >= NR_OPP)
		return 0;
	return priv->table[cluster][index].frequency;
}

static int mcupm_cpufreq_init(struct cpufreq_policy *policy)
{
	struct mcupm_cpufreq *priv = cpufreq_get_driver_data();
	struct of_phandle_args args;
	unsigned int cluster;
	int ret;

	ret = of_perf_domain_get_sharing_cpumask(policy->cpu, "performance-domains",
						 "#performance-domain-cells",
						 policy->cpus, &args);
	if (ret < 0)
		return ret;
	cluster = args.args[0];
	of_node_put(args.np);
	if (cluster >= NR_CPU_CLUSTERS)
		return -EINVAL;

	policy->driver_data = (void *)(unsigned long)cluster;
	policy->freq_table = priv->table[cluster];
	policy->cpuinfo.transition_latency = CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS;
	policy->fast_switch_possible = true;

	writel(CLUSTER_ON, priv->csram + CSRAM_CLUSTER_ONOFF + 4 * cluster);
	return 0;
}

/*
 * Energy model: power of one busy CPU, C * f * V^2, with the voltages the
 * firmware was given (table or per-board). Lowest OPP at or above *khz.
 */
static int mcupm_cpufreq_active_power(struct device *cpu_dev, unsigned long *uw,
				      unsigned long *khz)
{
	struct mcupm_cpufreq *priv = cpufreq_get_driver_data();
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu_dev->id);
	unsigned long cluster;
	u32 coeff, mv;
	u64 power;
	int i, ret;

	if (!policy)
		return -EINVAL;

	ret = of_property_read_u32(cpu_dev->of_node, "dynamic-power-coefficient",
				   &coeff);
	if (ret)
		return ret;

	cluster = (unsigned long)policy->driver_data;
	for (i = NR_OPP - 1; i >= 0; i--) {
		unsigned int freq = priv->table[cluster][i].frequency;

		if (freq != CPUFREQ_ENTRY_INVALID && freq >= *khz)
			break;
	}
	if (i < 0)
		return -EINVAL;

	*khz = priv->table[cluster][i].frequency;
	mv = priv->vproc[cluster][i] * VPROC_STEP_UV / 1000;
	/* coefficient in uW/MHz/V^2 */
	power = (u64)coeff * priv->soc->opp[cluster][i].mhz * mv * mv;
	*uw = div_u64(power, 1000000);

	return 0;
}

static void mcupm_cpufreq_register_em(struct cpufreq_policy *policy)
{
	struct em_data_callback em_cb = EM_DATA_CB(mcupm_cpufreq_active_power);
	struct mcupm_cpufreq *priv = cpufreq_get_driver_data();
	unsigned long cluster = (unsigned long)policy->driver_data;

	em_dev_register_perf_domain(get_cpu_device(policy->cpu),
				    NR_OPP - priv->soc->max_opp[cluster],
				    &em_cb, policy->cpus, true);
}

static struct cpufreq_driver mcupm_cpufreq_driver = {
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK |
			  CPUFREQ_HAVE_GOVERNOR_PER_POLICY |
			  CPUFREQ_IS_COOLING_DEV,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= mcupm_cpufreq_target_index,
	.fast_switch	= mcupm_cpufreq_fast_switch,
	.get		= mcupm_cpufreq_get,
	.init		= mcupm_cpufreq_init,
	.register_em	= mcupm_cpufreq_register_em,
	.name		= "mcupm-cpufreq",
};

static int mcupm_cpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mcupm_cpufreq *priv;
	unsigned int c, i;
	u32 devinfo, cur;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;
	priv->soc = of_device_get_match_data(dev);

	ret = mcupm_read_devinfo(7, &devinfo);
	if (ret)
		return dev_err_probe(dev, ret, "no speed bin (atag,devinfo)\n");
	if ((devinfo & 0xf) != priv->soc->speed_bin)
		return dev_err_probe(dev, -ENODEV,
				     "speed bin %u: no verified OPP table\n",
				     devinfo & 0xf);

	priv->csram = devm_platform_ioremap_resource_byname(pdev, "csram");
	if (IS_ERR(priv->csram))
		return PTR_ERR(priv->csram);
	priv->mbox = devm_platform_ioremap_resource_byname(pdev, "mbox");
	if (IS_ERR(priv->mbox))
		return PTR_ERR(priv->mbox);
	priv->mbox_ctrl = devm_platform_ioremap_resource_byname(pdev, "mbox-ctrl");
	if (IS_ERR(priv->mbox_ctrl))
		return PTR_ERR(priv->mbox_ctrl);

	for (c = 0; c < NR_CPU_CLUSTERS; c++) {
		for (i = 0; i < NR_OPP; i++) {
			priv->table[c][i].frequency = i < priv->soc->max_opp[c] ?
				CPUFREQ_ENTRY_INVALID :
				priv->soc->opp[c][i].mhz * 1000;
			priv->table[c][i].driver_data = i;
		}
		priv->table[c][NR_OPP].frequency = CPUFREQ_TABLE_END;
	}

	mcupm_init_vproc(priv);
	mcupm_fill_csram(priv);

	ret = mcupm_dvfs_cmd(priv, IPI_DVFS_INIT_PTBL, 0);
	if (ret)
		return ret;

	/* Start every cluster at its lowest OPP; the governor raises it. */
	writel(1, priv->csram + CSRAM_SCHED_DIS);
	for (c = 0; c < NR_CPU_CLUSTERS; c++)
		writel(NR_OPP - 1, priv->csram + CSRAM_TARGET + 4 * c);
	mb();	/* targets set before DVFS starts */

	ret = mcupm_dvfs_cmd(priv, IPI_DVFS_INIT, priv->soc->cpu_level);
	if (ret)
		return ret;

	for (c = 0; c < NR_CPU_CLUSTERS; c++)
		writel(CLUSTER_ON, priv->csram + CSRAM_CLUSTER_ONOFF + 4 * c);

	for (c = 0; c < NR_CPU_CLUSTERS; c++) {
		ret = mcupm_wait_opp(priv, c, NR_OPP - 1);
		if (ret) {
			/*
			 * The firmware reports a cluster's OPP only when it
			 * changes it; a cluster already at the lowest OPP's
			 * clock and voltage stays unreported. Step one OPP up
			 * and back to get a confirmed state.
			 */
			writel(NR_OPP - 2, priv->csram + CSRAM_TARGET + 4 * c);
			ret = mcupm_wait_opp(priv, c, NR_OPP - 2);
			writel(NR_OPP - 1, priv->csram + CSRAM_TARGET + 4 * c);
			if (!ret)
				ret = mcupm_wait_opp(priv, c, NR_OPP - 1);
		}
		if (ret) {
			cur = readl(priv->csram + CSRAM_CUR_FREQ + 4 * c);
			dev_err(dev, "cluster %u: firmware reports OPP %u, expected %u\n",
				c, cur, NR_OPP - 1);
			return ret;
		}
	}
	dev_info(dev, "MCUPM DVFS running, speed bin %u, clusters at lowest OPP\n",
		 priv->soc->speed_bin);

	mcupm_cpufreq_driver.driver_data = priv;
	ret = cpufreq_register_driver(&mcupm_cpufreq_driver);
	if (ret)
		dev_err(dev, "failed to register cpufreq driver: %d\n", ret);
	return ret;
}

static const struct of_device_id mcupm_cpufreq_match[] = {
	{ .compatible = "mediatek,mt6877-cpufreq-mcupm", .data = &mt6877_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mcupm_cpufreq_match);

static struct platform_driver mcupm_cpufreq_platdrv = {
	.probe = mcupm_cpufreq_probe,
	.driver = {
		.name = "mtk-cpufreq-mcupm",
		.of_match_table = mcupm_cpufreq_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mcupm_cpufreq_platdrv);

MODULE_DESCRIPTION("MediaTek hybrid (MCUPM) CPU DVFS driver");
MODULE_LICENSE("GPL");
