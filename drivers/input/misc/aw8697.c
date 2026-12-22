// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Armandas Kvietkus <armandas.kvietkus@proton.me>
 * Copyright (C) 2025 Griffin Kroah-Hartman <griffin.kroah@fairphone.com>
 * Copyright (c) 2021 AWINIC Technology CO., LTD
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define AW8697_ID_REG				0x00
#define AW8697_ID_SOFTRST			0xaa
#define AW8697_CHIPID				0x97

#define AW8697_SYSINT_REG			0x02
#define AW8697_SYSINT_BSTERRI			BIT(7)
#define AW8697_SYSINT_OVI			BIT(6)
#define AW8697_SYSINT_UVLI			BIT(5)
#define AW8697_SYSINT_FF_AEI			BIT(4)
#define AW8697_SYSINT_FF_AFI			BIT(3)
#define AW8697_SYSINT_OCDI			BIT(2)
#define AW8697_SYSINT_OTI			BIT(1)
#define AW8697_SYSINT_DONEI			BIT(0)

#define AW8697_SYSINTM_REG			0x03
#define AW8697_SYSINTM_BSTERRM			BIT(7)
#define AW8697_SYSINTM_UVLM			BIT(5)
#define AW8697_SYSINTM_FF_AEM			BIT(4)
#define AW8697_SYSINTM_FF_AFM			BIT(3)
#define AW8697_SYSINTM_DONEM			BIT(0)

#define AW8697_SYSCTRL_REG			0x04
#define AW8697_SYSCTRL_RAMINIT			BIT(5)
#define AW8697_SYSCTRL_PLAY_MODE_MASK		GENMASK(3, 2)
#define AW8697_SYSCTRL_PLAY_MODE_RAM		0
#define AW8697_SYSCTRL_PLAY_MODE_CONT		2
#define AW8697_SYSCTRL_BST_MODE_BOOST		BIT(1)
#define AW8697_SYSCTRL_WORK_MODE_STANDBY	BIT(0)

#define AW8697_GO_REG				0x05
#define AW8697_GO				BIT(0)

#define AW8697_WAVSEQ1_REG			0x07
#define AW8697_WAVSEQ2_REG			0x08
#define AW8697_WAVSEQ_WAV_MASK			GENMASK(6, 0)

#define AW8697_WAVLOOP1_REG			0x0f
#define AW8697_WAVLOOP1_SEQ1_MASK		GENMASK(7, 4)
#define AW8697_WAVLOOP_INFINITE			0x0f

#define AW8697_DBGCTRL_REG			0x20
#define AW8697_DBGCTRL_INT_MODE_EDGE		BIT(2)

#define AW8697_BASEADDRH_REG			0x21
#define AW8697_BASEADDRL_REG			0x22

#define AW8697_DATCTRL_REG			0x2b
#define AW8697_DATCTRL_FC_1000HZ		GENMASK(7, 6)
#define AW8697_DATCTRL_LPF_EN			BIT(5)

#define AW8697_PWMPRC_REG			0x2d
#define AW8697_PWMPRC_PRC_EN			BIT(7)

#define AW8697_PWMDBG_REG			0x2e
#define AW8697_PWMDBG_PWM_MODE_MASK		GENMASK(6, 5)
#define AW8697_PWMDBG_PWM_24K			2

#define AW8697_BSTDBG1_REG			0x31
#define AW8697_BSTDBG2_REG			0x32
#define AW8697_BSTDBG3_REG			0x33

#define AW8697_BSTCFG_REG			0x34
#define AW8697_BSTCFG_PEAKCUR_MASK		GENMASK(2, 0)
#define AW8697_BSTCFG_PEAKCUR_3P5A		5

#define AW8697_ANADBG_REG			0x35
#define AW8697_ANADBG_IOC_MASK			GENMASK(3, 2)
#define AW8697_ANADBG_IOC_4P65A			3

#define AW8697_ANACTRL_REG			0x36
#define AW8697_ANACTRL_LRA_SRC_REG		BIT(5)

#define AW8697_DATDBG_REG			0x39

#define AW8697_BSTDBG4_REG			0x3a
#define AW8697_BSTDBG4_BSTVOL_MASK		GENMASK(5, 1)
#define AW8697_BSTDBG4_BSTVOL			0x0e

#define AW8697_PRLVL_REG			0x3e
#define AW8697_PRLVL_PR_EN			BIT(7)

#define AW8697_RAMADDRH_REG			0x40
#define AW8697_RAMADDRL_REG			0x41
#define AW8697_RAMDATA_REG			0x42

#define AW8697_GLBSTATE_REG			0x46
#define AW8697_GLBSTATE_STATE_MASK		GENMASK(3, 0)
#define AW8697_GLBSTATE_STANDBY			0

#define AW8697_BSTAUTO_REG			0x47
#define AW8697_BSTAUTO_AUTOSW			BIT(2)

#define AW8697_CONTCTRL_REG			0x48
#define AW8697_CONTCTRL_CLOSE_PLAYBACK		BIT(3)
#define AW8697_CONTCTRL_F0_DETECT		BIT(2)

#define AW8697_FPREH_REG			0x49
#define AW8697_FPREL_REG			0x4a

#define AW8697_TRIMLRA_REG			0x5b
#define AW8697_TRIMLRA_MASK			GENMASK(5, 0)

#define AW8697_RSPARE_REG			0x5d

#define AW8697_DETCTRL_REG			0x5f
#define AW8697_DETCTRL_PROTECT_NO_ACTION	BIT(5)

#define AW8697_ADCTEST_REG			0x66
#define AW8697_ADCTEST_VBAT_HW			BIT(6)

#define AW8697_FLRAF0H_REG			0x68
#define AW8697_FLRAF0L_REG			0x69

#define AW8697_DRVLVL_REG			0x7b
#define AW8697_DRVLVL_F0_DETECT			0x49

#define AW8697_NUMF01_REG			0x7d
#define AW8697_NUMF01_PRE_MASK			GENMASK(7, 4)
#define AW8697_NUMF01_WAIT_MASK			GENMASK(3, 0)
#define AW8697_NUMF02_REG			0x7e
#define AW8697_NUMF03_REG			0x7f

#define AW8697_F0_PRE_NUM			9
#define AW8697_F0_WAIT_NUM			3
#define AW8697_F0_REPEAT_NUM			1
#define AW8697_F0_TRACE_NUM			31
#define AW8697_F0_CLK_DHZ			3846154
#define AW8697_F0_REF_DHZ			1700
#define AW8697_F0_TOLERANCE_PCT			7
#define AW8697_TRIM_STEPS_PER_UNIT		400

#define AW8697_RAM_BASE_ADDR			0x800
#define AW8697_GAIN_MAX				0x80

/* longest uninterrupted vibration */
#define AW8697_MAX_PLAY_TIME			(10 * HZ)

/*
 * Clearing GO less than about 1 ms after setting it leaves the chip playing
 * instead of entering standby.
 */
#define AW8697_MIN_PLAY_TIME_US			3000

/*
 * Vendor waveform file: checksum and base address (big endian), then the RAM
 * image: version, start and end address of each waveform, samples at 24 kHz.
 * The last waveform is the looped buzz, the others are one-shot clicks.
 */
#define AW8697_FW_NAME				"aw8697_haptic.bin"
#define AW8697_FW_HDR_SIZE			4
#define AW8697_FW_MAX_SIZE			4096
#define AW8697_SAMPLES_PER_MS			24
#define AW8697_MAX_CLICKS			16

/* effects up to this length play a click, if the waveform file is there */
#define AW8697_CLICK_MAX_MS			30
/* a click is followed by a pause, so that clicks can't add up to a buzz */
#define AW8697_CLICK_DUTY			4

static unsigned int click = 1;
module_param(click, uint, 0644);
MODULE_PARM_DESC(click, "Click waveform for short effects (default 1, 0: the one closest in length)");

static bool click_boost;
module_param(click_boost, bool, 0644);
MODULE_PARM_DESC(click_boost, "Use the boost converter for clicks, like the vendor");

struct aw8697_data {
	struct delayed_work play_work;
	struct device *dev;
	struct input_dev *input_dev;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	u16 level;		/* wanted, under the input event_lock */
	u16 playing;		/* set in the chip, play_work only */
	unsigned long stop_at;	/* under the input event_lock */
	ktime_t started;	/* when GO was last set */

	u8 buzz_wave;		/* number of the looped waveform */
	u8 num_clicks;
	unsigned int click_ms[AW8697_MAX_CLICKS];
	u8 click;		/* wanted, under the input event_lock */
	u16 click_level;	/* under the input event_lock */
	u16 gain;		/* under the input event_lock */
	unsigned long next_click; /* under the input event_lock */
	int (*memless_playback)(struct input_dev *dev, int id, int value);
	void (*memless_set_gain)(struct input_dev *dev, u16 gain);
	bool suspended;
	bool dead;		/* held in reset after an I2C error */
};

static const struct regmap_config aw8697_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.cache_type = REGCACHE_NONE,
	.max_register = 0x7f,
};

static const u8 aw8697_waveform[] = {
	0x00, 0x02, 0x03, 0x05, 0x07, 0x08, 0x0a, 0x0c, 0x0d, 0x0f, 0x10, 0x12,
	0x13, 0x15, 0x16, 0x17, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20,
	0x21, 0x22, 0x23, 0x23, 0x24, 0x24, 0x25, 0x25, 0x26, 0x26, 0x26, 0x26,
	0x26, 0x26, 0x26, 0x26, 0x25, 0x25, 0x24, 0x24, 0x23, 0x23, 0x22, 0x21,
	0x20, 0x1f, 0x1e, 0x1d, 0x1c, 0x1b, 0x1a, 0x19, 0x17, 0x16, 0x15, 0x13,
	0x12, 0x10, 0x0f, 0x0d, 0x0c, 0x0a, 0x08, 0x07, 0x05, 0x03, 0x02, 0x00,
	0xfe, 0xfd, 0xfb, 0xf9, 0xf8, 0xf6, 0xf4, 0xf3, 0xf1, 0xf0, 0xee, 0xed,
	0xeb, 0xea, 0xe9, 0xe7, 0xe6, 0xe5, 0xe4, 0xe3, 0xe2, 0xe1, 0xe0, 0xdf,
	0xde, 0xdd, 0xdd, 0xdc, 0xdc, 0xdb, 0xdb, 0xda, 0xda, 0xda, 0xda, 0xda,
	0xda, 0xda, 0xda, 0xdb, 0xdb, 0xdc, 0xdc, 0xdd, 0xdd, 0xde, 0xdf, 0xe0,
	0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe9, 0xea, 0xeb, 0xed, 0xee,
	0xf0, 0xf1, 0xf3, 0xf4, 0xf6, 0xf8, 0xf9, 0xfb, 0xfd, 0xfe,
};

struct aw8697_sram_header {
	u8 version;
	__be16 start_address;
	__be16 end_address;
} __packed;

static const struct aw8697_sram_header aw8697_sram_header = {
	.version = 0x01,
	.start_address = cpu_to_be16(AW8697_RAM_BASE_ADDR +
				     sizeof(struct aw8697_sram_header)),
	.end_address = cpu_to_be16(AW8697_RAM_BASE_ADDR +
				   sizeof(struct aw8697_sram_header) +
				   ARRAY_SIZE(aw8697_waveform) - 1),
};

static int aw8697_stop(struct aw8697_data *haptics)
{
	s64 played = ktime_us_delta(ktime_get(), haptics->started);
	unsigned int val;
	int err;

	if (played < AW8697_MIN_PLAY_TIME_US)
		fsleep(AW8697_MIN_PLAY_TIME_US - played);

	err = regmap_clear_bits(haptics->regmap, AW8697_GO_REG, AW8697_GO);
	if (err)
		return err;

	err = regmap_read_poll_timeout(haptics->regmap, AW8697_GLBSTATE_REG, val,
				       FIELD_GET(AW8697_GLBSTATE_STATE_MASK, val) ==
						AW8697_GLBSTATE_STANDBY,
				       2500, 2500 * 100);
	if (err)
		dev_warn(haptics->dev, "Failed to enter standby, forcing it\n");

	/* under-voltage is only meaningful while the chip is active */
	err = regmap_set_bits(haptics->regmap, AW8697_SYSINTM_REG,
			      AW8697_SYSINTM_UVLM);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_SYSCTRL_REG,
				 AW8697_SYSCTRL_BST_MODE_BOOST |
					AW8697_SYSCTRL_WORK_MODE_STANDBY,
				 AW8697_SYSCTRL_WORK_MODE_STANDBY);
	if (err)
		return err;

	return 0;
}

/*
 * The boost converter stays in bypass for anything that loops, like in the
 * vendor's driver. The vendor uses it for clicks; here that is optional.
 */
static int aw8697_play(struct aw8697_data *haptics, u8 wave, bool loop,
		       bool boost, u16 level)
{
	unsigned int val;
	int err;

	err = aw8697_stop(haptics);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_WAVSEQ1_REG,
				 AW8697_WAVSEQ_WAV_MASK,
				 FIELD_PREP(AW8697_WAVSEQ_WAV_MASK, wave));
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_WAVSEQ2_REG,
				 AW8697_WAVSEQ_WAV_MASK, 0);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_WAVLOOP1_REG,
				 AW8697_WAVLOOP1_SEQ1_MASK,
				 FIELD_PREP(AW8697_WAVLOOP1_SEQ1_MASK,
					    loop ? AW8697_WAVLOOP_INFINITE : 0));
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_DATDBG_REG,
			   level * AW8697_GAIN_MAX / U16_MAX);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_SYSCTRL_REG,
				 AW8697_SYSCTRL_PLAY_MODE_MASK |
					AW8697_SYSCTRL_BST_MODE_BOOST |
					AW8697_SYSCTRL_WORK_MODE_STANDBY,
				 FIELD_PREP(AW8697_SYSCTRL_PLAY_MODE_MASK,
					    AW8697_SYSCTRL_PLAY_MODE_RAM) |
				 (boost ? AW8697_SYSCTRL_BST_MODE_BOOST : 0));
	if (err)
		return err;

	/* reading clears what was latched while the chip was in standby */
	err = regmap_read(haptics->regmap, AW8697_SYSINT_REG, &val);
	if (err)
		return err;

	err = regmap_clear_bits(haptics->regmap, AW8697_SYSINTM_REG,
				AW8697_SYSINTM_UVLM);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_GO_REG, AW8697_GO);
	if (err)
		return err;

	haptics->started = ktime_get();

	return 0;
}

static void aw8697_play_work(struct work_struct *work)
{
	struct aw8697_data *haptics = container_of(to_delayed_work(work),
						   struct aw8697_data, play_work);
	unsigned long now = jiffies, stop_at;
	bool timeout = false;
	u16 level, click_level;
	u8 wave;
	int err = 0;

	scoped_guard(spinlock_irq, &haptics->input_dev->event_lock) {
		stop_at = haptics->stop_at;
		if (haptics->level && time_after_eq(now, stop_at)) {
			haptics->level = 0;
			timeout = true;
		}
		level = haptics->level;
		wave = haptics->click;
		click_level = haptics->click_level;
		haptics->click = 0;
	}

	if (timeout)
		dev_info(haptics->dev, "Vibration stopped after %d s\n",
			 AW8697_MAX_PLAY_TIME / HZ);

	if (level) {
		/* a buzz wins over a click */
		wave = 0;
		if (level != haptics->playing)
			err = aw8697_play(haptics, haptics->buzz_wave, true,
					  false, level);
	} else if (wave) {
		err = aw8697_play(haptics, wave, false,
				  READ_ONCE(click_boost), click_level);
	} else {
		err = aw8697_stop(haptics);
	}

	if (err) {
		dev_err(haptics->dev, "Failed to set playback state: %d\n", err);
		/* the chip's state is unknown: force it off */
		gpiod_set_value_cansleep(haptics->reset_gpio, 1);
		haptics->dead = true;
		return;
	}

	haptics->playing = level;

	/* a newer request that is already queued wins over the time limit */
	if (level)
		schedule_delayed_work(&haptics->play_work, stop_at - now);
	else if (wave)	/* clicks end by themselves, then enter standby */
		schedule_delayed_work(&haptics->play_work,
				      msecs_to_jiffies(haptics->click_ms[wave - 1] + 10));
}

static u8 aw8697_find_click(struct aw8697_data *haptics, unsigned int ms)
{
	unsigned int forced = READ_ONCE(click);
	int i, best = 0;

	if (forced && forced <= haptics->num_clicks)
		return forced;

	for (i = 1; i < haptics->num_clicks; i++)
		if (abs_diff(haptics->click_ms[i], ms) <
		    abs_diff(haptics->click_ms[best], ms))
			best = i;

	return best + 1;
}

/* ff-memless doesn't tell how long an effect is: catch the short ones here */
static int aw8697_playback(struct input_dev *dev, int id, int value)
{
	struct aw8697_data *haptics = input_get_drvdata(dev);
	struct ff_effect *effect = &dev->ff->effects[id];
	u16 level;
	u8 wave;

	lockdep_assert_held(&dev->event_lock);

	if (value != 1 || !haptics->num_clicks || effect->type != FF_RUMBLE ||
	    effect->replay.delay || !effect->replay.length ||
	    effect->replay.length > AW8697_CLICK_MAX_MS)
		return haptics->memless_playback(dev, id, value);

	level = effect->u.rumble.strong_magnitude;
	if (!level)
		level = effect->u.rumble.weak_magnitude;
	level = (u32)level * haptics->gain / U16_MAX;

	if (!level || haptics->level || haptics->suspended || haptics->dead ||
	    time_before(jiffies, haptics->next_click))
		return 0;

	wave = aw8697_find_click(haptics, effect->replay.length);
	haptics->click = wave;
	haptics->click_level = level;
	haptics->next_click = jiffies +
		msecs_to_jiffies(haptics->click_ms[wave - 1] * AW8697_CLICK_DUTY);
	mod_delayed_work(system_percpu_wq, &haptics->play_work, 0);

	return 0;
}

static void aw8697_set_gain(struct input_dev *dev, u16 gain)
{
	struct aw8697_data *haptics = input_get_drvdata(dev);

	haptics->gain = gain;
	haptics->memless_set_gain(dev, gain);
}

static int aw8697_play_effect(struct input_dev *dev, void *data,
			      struct ff_effect *effect)
{
	struct aw8697_data *haptics = input_get_drvdata(dev);
	u16 level;

	level = effect->u.rumble.strong_magnitude;
	if (!level)
		level = effect->u.rumble.weak_magnitude;

	if (haptics->suspended || haptics->dead || haptics->level == level)
		return 0;

	/* changing the strength doesn't extend the time limit */
	if (!haptics->level)
		haptics->stop_at = jiffies + AW8697_MAX_PLAY_TIME;
	haptics->level = level;
	mod_delayed_work(system_percpu_wq, &haptics->play_work, 0);

	return 0;
}

static void aw8697_halt(struct aw8697_data *haptics)
{
	int err;

	cancel_delayed_work_sync(&haptics->play_work);
	haptics->level = 0;
	haptics->playing = 0;
	haptics->click = 0;

	if (haptics->dead)
		return;

	err = aw8697_stop(haptics);
	if (err)
		dev_err(haptics->dev, "Failed to stop playback: %d\n", err);
}

static void aw8697_close(struct input_dev *input)
{
	struct aw8697_data *haptics = input_get_drvdata(input);

	aw8697_halt(haptics);
}

static int aw8697_hw_init(struct aw8697_data *haptics)
{
	int err;

	err = regmap_update_bits(haptics->regmap, AW8697_PWMDBG_REG,
				 AW8697_PWMDBG_PWM_MODE_MASK,
				 FIELD_PREP(AW8697_PWMDBG_PWM_MODE_MASK,
					    AW8697_PWMDBG_PWM_24K));
	if (err)
		return err;

	/* motor protection: shut the output down when it is overdriven */
	err = regmap_clear_bits(haptics->regmap, AW8697_DETCTRL_REG,
				AW8697_DETCTRL_PROTECT_NO_ACTION);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_PWMPRC_REG,
			      AW8697_PWMPRC_PRC_EN);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_PRLVL_REG,
			      AW8697_PRLVL_PR_EN);
	if (err)
		return err;

	/* the boost converter isn't used, but don't leave its limits open */
	err = regmap_update_bits(haptics->regmap, AW8697_BSTCFG_REG,
				 AW8697_BSTCFG_PEAKCUR_MASK,
				 FIELD_PREP(AW8697_BSTCFG_PEAKCUR_MASK,
					    AW8697_BSTCFG_PEAKCUR_3P5A));
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_BSTDBG4_REG,
				 AW8697_BSTDBG4_BSTVOL_MASK,
				 FIELD_PREP(AW8697_BSTDBG4_BSTVOL_MASK,
					    AW8697_BSTDBG4_BSTVOL));
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_ADCTEST_REG,
			      AW8697_ADCTEST_VBAT_HW);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_BSTDBG1_REG, 0x30);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_BSTDBG2_REG, 0xeb);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_BSTDBG3_REG, 0xd4);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_ANADBG_REG,
				 AW8697_ANADBG_IOC_MASK,
				 FIELD_PREP(AW8697_ANADBG_IOC_MASK,
					    AW8697_ANADBG_IOC_4P65A));
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_RSPARE_REG, 0x68);
	if (err)
		return err;

	err = regmap_clear_bits(haptics->regmap, AW8697_BSTAUTO_REG,
				AW8697_BSTAUTO_AUTOSW);
	if (err)
		return err;

	return 0;
}

static int aw8697_check_firmware(struct aw8697_data *haptics,
				 const struct firmware *fw)
{
	const u8 *ram = fw->data + AW8697_FW_HDR_SIZE;
	unsigned int size, table, start, end, sum = 0;
	int i, waves;

	if (fw->size < AW8697_FW_HDR_SIZE + 9 || fw->size > AW8697_FW_MAX_SIZE)
		return -EINVAL;

	for (i = 2; i < fw->size; i++)
		sum += fw->data[i];
	if ((sum & 0xffff) != get_unaligned_be16(fw->data) ||
	    get_unaligned_be16(fw->data + 2) != AW8697_RAM_BASE_ADDR)
		return -EINVAL;

	/* the samples start right after the address table */
	size = fw->size - AW8697_FW_HDR_SIZE;
	table = get_unaligned_be16(ram + 1) - AW8697_RAM_BASE_ADDR;
	if (table > size || table % 4 != 1)
		return -EINVAL;
	waves = table / 4;
	if (waves < 2 || waves > AW8697_MAX_CLICKS + 1)
		return -EINVAL;

	for (i = 0; i < waves; i++) {
		start = get_unaligned_be16(ram + 1 + 4 * i) - AW8697_RAM_BASE_ADDR;
		end = get_unaligned_be16(ram + 3 + 4 * i) - AW8697_RAM_BASE_ADDR;
		if (start < table || end < start || end >= size)
			return -EINVAL;
		if (i == waves - 1)
			break;
		start = DIV_ROUND_CLOSEST(end - start + 1, AW8697_SAMPLES_PER_MS);
		if (!start || start > AW8697_CLICK_MAX_MS)
			return -EINVAL;
		haptics->click_ms[i] = start;
	}

	haptics->num_clicks = waves - 1;
	haptics->buzz_wave = waves;

	return 0;
}

static int aw8697_ram_write(struct aw8697_data *haptics)
{
	const struct firmware *fw;
	int err;

	haptics->buzz_wave = 1;

	if (!firmware_request_nowarn(&fw, AW8697_FW_NAME, haptics->dev)) {
		err = aw8697_check_firmware(haptics, fw);
		if (err)
			dev_warn(haptics->dev, "%s is not valid, no clicks\n",
				 AW8697_FW_NAME);
		else
			err = regmap_noinc_write(haptics->regmap,
						 AW8697_RAMDATA_REG,
						 fw->data + AW8697_FW_HDR_SIZE,
						 fw->size - AW8697_FW_HDR_SIZE);
		release_firmware(fw);
		if (haptics->num_clicks) {
			dev_info(haptics->dev, "%d click waveforms\n",
				 haptics->num_clicks);
			return err;
		}
	}

	err = regmap_noinc_write(haptics->regmap, AW8697_RAMDATA_REG,
				 &aw8697_sram_header, sizeof(aw8697_sram_header));
	if (err)
		return err;

	return regmap_noinc_write(haptics->regmap, AW8697_RAMDATA_REG,
				  aw8697_waveform, ARRAY_SIZE(aw8697_waveform));
}

static int aw8697_ram_init(struct aw8697_data *haptics)
{
	int err;

	err = regmap_set_bits(haptics->regmap, AW8697_SYSCTRL_REG,
			      AW8697_SYSCTRL_RAMINIT);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_BASEADDRH_REG,
			   AW8697_RAM_BASE_ADDR >> 8);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_BASEADDRL_REG,
			   AW8697_RAM_BASE_ADDR & 0xff);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_RAMADDRH_REG,
			   AW8697_RAM_BASE_ADDR >> 8);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_RAMADDRL_REG,
			   AW8697_RAM_BASE_ADDR & 0xff);
	if (err)
		return err;

	err = aw8697_ram_write(haptics);
	if (err)
		return err;

	err = regmap_clear_bits(haptics->regmap, AW8697_SYSCTRL_REG,
				AW8697_SYSCTRL_RAMINIT);
	if (err)
		return err;

	return 0;
}

static int aw8697_f0_measure(struct aw8697_data *haptics, unsigned int *period)
{
	unsigned int fpre = AW8697_F0_CLK_DHZ / AW8697_F0_REF_DHZ;
	unsigned int val;
	u8 buf[2];
	int err;

	err = regmap_update_bits(haptics->regmap, AW8697_SYSCTRL_REG,
				 AW8697_SYSCTRL_PLAY_MODE_MASK |
					AW8697_SYSCTRL_BST_MODE_BOOST |
					AW8697_SYSCTRL_WORK_MODE_STANDBY,
				 FIELD_PREP(AW8697_SYSCTRL_PLAY_MODE_MASK,
					    AW8697_SYSCTRL_PLAY_MODE_CONT));
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_CONTCTRL_REG,
				 AW8697_CONTCTRL_CLOSE_PLAYBACK |
					AW8697_CONTCTRL_F0_DETECT,
				 AW8697_CONTCTRL_F0_DETECT);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_DATCTRL_REG,
			      AW8697_DATCTRL_FC_1000HZ | AW8697_DATCTRL_LPF_EN);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_ANACTRL_REG,
			      AW8697_ANACTRL_LRA_SRC_REG);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_FPREH_REG, fpre >> 8);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_FPREL_REG, fpre & 0xff);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_DRVLVL_REG,
			   AW8697_DRVLVL_F0_DETECT);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_NUMF01_REG,
			   FIELD_PREP(AW8697_NUMF01_PRE_MASK, AW8697_F0_PRE_NUM) |
			   FIELD_PREP(AW8697_NUMF01_WAIT_MASK, AW8697_F0_WAIT_NUM));
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_NUMF02_REG,
			   AW8697_F0_REPEAT_NUM);
	if (err)
		return err;

	err = regmap_write(haptics->regmap, AW8697_NUMF03_REG,
			   AW8697_F0_TRACE_NUM);
	if (err)
		return err;

	err = regmap_read(haptics->regmap, AW8697_SYSINT_REG, &val);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_GO_REG, AW8697_GO);
	if (err)
		return err;

	err = regmap_read_poll_timeout(haptics->regmap, AW8697_SYSINT_REG, val,
				       val & AW8697_SYSINT_DONEI,
				       10000, 500000);
	if (err)
		return err;

	err = regmap_bulk_read(haptics->regmap, AW8697_FLRAF0H_REG, buf,
			       sizeof(buf));
	if (err)
		return err;

	*period = (buf[0] << 8) | buf[1];

	return 0;
}

static int aw8697_f0_calibrate(struct aw8697_data *haptics)
{
	unsigned int period = 0;
	int f0, step, err, ret;

	err = regmap_write(haptics->regmap, AW8697_TRIMLRA_REG, 0);
	if (err)
		return err;

	ret = aw8697_f0_measure(haptics, &period);

	err = aw8697_stop(haptics);
	if (err)
		return err;

	err = regmap_update_bits(haptics->regmap, AW8697_CONTCTRL_REG,
				 AW8697_CONTCTRL_CLOSE_PLAYBACK |
					AW8697_CONTCTRL_F0_DETECT,
				 AW8697_CONTCTRL_CLOSE_PLAYBACK);
	if (err)
		return err;

	if (ret)
		return ret;

	if (!period)
		return -EINVAL;

	f0 = AW8697_F0_CLK_DHZ / period;
	if (abs(f0 - AW8697_F0_REF_DHZ) * 100 >
	    AW8697_F0_REF_DHZ * AW8697_F0_TOLERANCE_PCT)
		return -ERANGE;

	step = DIV_ROUND_CLOSEST((f0 - AW8697_F0_REF_DHZ) *
				 AW8697_TRIM_STEPS_PER_UNIT, f0);

	dev_dbg(haptics->dev, "LRA f0 %d.%d Hz, trim %d\n",
		f0 / 10, f0 % 10, step);

	err = regmap_write(haptics->regmap, AW8697_TRIMLRA_REG,
			   step & AW8697_TRIMLRA_MASK);
	if (err)
		return err;

	return 0;
}

static irqreturn_t aw8697_irq(int irq, void *data)
{
	struct aw8697_data *haptics = data;
	struct device *dev = haptics->dev;
	unsigned int val;
	int err;

	err = regmap_read(haptics->regmap, AW8697_SYSINT_REG, &val);
	if (err) {
		dev_err(dev, "Failed to read SYSINT register: %d\n", err);
		return IRQ_NONE;
	}

	if (val & AW8697_SYSINT_BSTERRI)
		dev_err(dev, "Boost error interrupt\n");
	if (val & AW8697_SYSINT_OVI)
		dev_err(dev, "Over voltage interrupt\n");
	if (val & AW8697_SYSINT_UVLI)
		dev_err(dev, "Under voltage lockout interrupt\n");
	if (val & AW8697_SYSINT_OCDI)
		dev_err(dev, "Over current interrupt\n");
	if (val & AW8697_SYSINT_OTI)
		dev_err(dev, "Over temperature interrupt\n");
	if (val & AW8697_SYSINT_DONEI)
		dev_dbg(dev, "Playback done\n");
	if (val & AW8697_SYSINT_FF_AFI)
		dev_dbg(dev, "FIFO almost full\n");
	if (val & AW8697_SYSINT_FF_AEI)
		dev_dbg(dev, "FIFO almost empty\n");

	return IRQ_HANDLED;
}

static void aw8697_hw_reset(struct aw8697_data *haptics)
{
	gpiod_set_value_cansleep(haptics->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(haptics->reset_gpio, 0);
	usleep_range(8000, 8500);
}

static int aw8697_detect(struct aw8697_data *haptics)
{
	unsigned int chip_id;
	int err;

	err = regmap_read(haptics->regmap, AW8697_ID_REG, &chip_id);
	if (err)
		return dev_err_probe(haptics->dev, err, "Failed to read chip ID\n");

	if (chip_id != AW8697_CHIPID)
		return dev_err_probe(haptics->dev, -ENODEV,
				     "Unexpected chip ID 0x%02x\n", chip_id);

	return 0;
}

static int aw8697_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw8697_data *haptics;
	unsigned int val;
	int err;

	haptics = devm_kzalloc(dev, sizeof(*haptics), GFP_KERNEL);
	if (!haptics)
		return -ENOMEM;

	haptics->dev = dev;
	i2c_set_clientdata(client, haptics);

	haptics->regmap = devm_regmap_init_i2c(client, &aw8697_regmap_config);
	if (IS_ERR(haptics->regmap))
		return dev_err_probe(dev, PTR_ERR(haptics->regmap),
				     "Failed to allocate register map\n");

	haptics->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(haptics->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(haptics->reset_gpio),
				     "Failed to get reset gpio\n");

	aw8697_hw_reset(haptics);

	err = regmap_write(haptics->regmap, AW8697_ID_REG, AW8697_ID_SOFTRST);
	if (err)
		return dev_err_probe(dev, err, "Failed to reset chip\n");

	usleep_range(3000, 3500);

	err = aw8697_detect(haptics);
	if (err)
		return err;

	err = regmap_set_bits(haptics->regmap, AW8697_DBGCTRL_REG,
			      AW8697_DBGCTRL_INT_MODE_EDGE);
	if (err)
		return dev_err_probe(dev, err, "Failed to set interrupt mode\n");

	err = regmap_write(haptics->regmap, AW8697_SYSINTM_REG,
			   AW8697_SYSINTM_BSTERRM | AW8697_SYSINTM_UVLM |
			   AW8697_SYSINTM_FF_AEM | AW8697_SYSINTM_FF_AFM |
			   AW8697_SYSINTM_DONEM);
	if (err)
		return dev_err_probe(dev, err, "Failed to set interrupt mask\n");

	err = aw8697_stop(haptics);
	if (err)
		return dev_err_probe(dev, err, "Failed to enter standby\n");

	err = aw8697_hw_init(haptics);
	if (err)
		return dev_err_probe(dev, err, "Failed to configure chip\n");

	err = aw8697_ram_init(haptics);
	if (err)
		return dev_err_probe(dev, err, "Failed to load waveform\n");

	err = aw8697_f0_calibrate(haptics);
	if (err)
		dev_warn(dev, "LRA f0 calibration failed: %d\n", err);

	err = regmap_read(haptics->regmap, AW8697_SYSINT_REG, &val);
	if (err)
		return dev_err_probe(dev, err, "Failed to clear interrupts\n");

	err = devm_request_threaded_irq(dev, client->irq, NULL, aw8697_irq,
					IRQF_ONESHOT, NULL, haptics);
	if (err)
		return dev_err_probe(dev, err, "Failed to request irq\n");

	/* released after the input device: nothing can queue it any more */
	err = devm_delayed_work_autocancel(dev, &haptics->play_work,
					   aw8697_play_work);
	if (err)
		return err;

	haptics->input_dev = devm_input_allocate_device(dev);
	if (!haptics->input_dev)
		return -ENOMEM;

	haptics->input_dev->name = "aw8697-haptics";
	haptics->input_dev->close = aw8697_close;
	input_set_drvdata(haptics->input_dev, haptics);
	input_set_capability(haptics->input_dev, EV_FF, FF_RUMBLE);

	err = input_ff_create_memless(haptics->input_dev, NULL, aw8697_play_effect);
	if (err)
		return dev_err_probe(dev, err, "Failed to create FF device\n");

	haptics->gain = U16_MAX;
	haptics->next_click = jiffies;
	haptics->memless_playback = haptics->input_dev->ff->playback;
	haptics->memless_set_gain = haptics->input_dev->ff->set_gain;
	haptics->input_dev->ff->playback = aw8697_playback;
	haptics->input_dev->ff->set_gain = aw8697_set_gain;

	err = input_register_device(haptics->input_dev);
	if (err)
		return dev_err_probe(dev, err, "Failed to register input device\n");

	return 0;
}

/* The chip runs from the battery: don't leave the motor on at power-off. */
static void aw8697_shutdown(struct i2c_client *client)
{
	struct aw8697_data *haptics = i2c_get_clientdata(client);

	disable_irq(client->irq);
	gpiod_set_value_cansleep(haptics->reset_gpio, 1);
}

static int aw8697_suspend(struct device *dev)
{
	struct aw8697_data *haptics = dev_get_drvdata(dev);

	guard(mutex)(&haptics->input_dev->mutex);

	scoped_guard(spinlock_irq, &haptics->input_dev->event_lock)
		haptics->suspended = true;

	if (input_device_enabled(haptics->input_dev))
		aw8697_halt(haptics);

	return 0;
}

static int aw8697_resume(struct device *dev)
{
	struct aw8697_data *haptics = dev_get_drvdata(dev);

	guard(mutex)(&haptics->input_dev->mutex);

	scoped_guard(spinlock_irq, &haptics->input_dev->event_lock)
		haptics->suspended = false;

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(aw8697_pm_ops, aw8697_suspend, aw8697_resume);

static const struct i2c_device_id aw8697_id[] = {
	{ .name = "aw8697" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw8697_id);

static const struct of_device_id aw8697_of_match[] = {
	{ .compatible = "awinic,aw8697" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw8697_of_match);

static struct i2c_driver aw8697_driver = {
	.driver = {
		.name = "aw8697-haptics",
		.of_match_table = aw8697_of_match,
		.pm = pm_sleep_ptr(&aw8697_pm_ops),
	},
	.probe = aw8697_probe,
	.shutdown = aw8697_shutdown,
	.id_table = aw8697_id,
};
module_i2c_driver(aw8697_driver);

MODULE_AUTHOR("Armandas Kvietkus <armandas.kvietkus@proton.me>");
MODULE_DESCRIPTION("Awinic AW8697 LRA haptics driver");
MODULE_FIRMWARE(AW8697_FW_NAME);
MODULE_LICENSE("GPL");
