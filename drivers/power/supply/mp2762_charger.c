// SPDX-License-Identifier: GPL-2.0-only
/*
 * MPS MP2762 two-cell buck-boost battery charger.
 *
 * A deliberately small driver: it charges with fixed limits taken from the
 * monitored battery node, clamped to hard caps in this file, and switches
 * charging on only while the battery temperature reported by the fuel
 * gauge is inside a safe window. No OTG, no interrupts; the chip's I2C
 * watchdog stays off and its own charge safety timer is armed.
 *
 * The register layout follows the vendor (Xiaomi) driver; there is no
 * public datasheet. The meaning of CHG_STAT is assumed to be the usual
 * MPS one (0 not charging, 1 pre-charge, 2 fast charge, 3 done).
 */

#include <linux/bitfield.h>
#include <linux/i2c.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define MP2762_REG_IINLIM0		0x00
#define MP2762_REG_VINMIN		0x01
#define MP2762_REG_ICC			0x02
#define MP2762_REG_IPRE_ITERM		0x03
#define MP2762_REG_VBATT		0x04
#define MP2762_REG_IOTG_VPRE		0x07
#define MP2762_REG_CTRL0		0x08
#define MP2762_REG_CTRL1		0x09
#define MP2762_REG_IINLIM1		0x0f
#define MP2762_REG_STATUS		0x13
#define MP2762_REG_FAULT		0x14
#define MP2762_REG_ADC_VBAT		0x16
#define MP2762_REG_ADC_VBUS		0x1c
#define MP2762_REG_ADC_IBUS		0x1e

#define MP2762_IINLIM_MASK		GENMASK(6, 0)	/* 50 mA/step */
#define MP2762_VINMIN_MASK		GENMASK(7, 0)	/* 100 mV/step */
#define MP2762_ICC_MASK			GENMASK(6, 0)	/* 50 mA/step */
#define MP2762_IPRE_MASK		GENMASK(7, 4)	/* 60 mA/step */
#define MP2762_ITERM_MASK		GENMASK(3, 0)	/* 100 mA/step */
#define MP2762_VBATT_MASK		GENMASK(6, 1)	/* 7425 mV + 25 mV/step */
#define MP2762_VRECHG_400MV		BIT(0)		/* 0: 200 mV, 1: 400 mV */
#define MP2762_VPRE_MASK		GENMASK(5, 4)	/* 5800 mV + 200 mV/step */

#define MP2762_CTRL0_OTG_EN		BIT(5)
#define MP2762_CTRL0_CHG_EN		BIT(4)
#define MP2762_CTRL0_SUSP_INPUT		BIT(3)

#define MP2762_CTRL1_TERM_EN		BIT(6)
#define MP2762_CTRL1_WTD_MASK		GENMASK(5, 4)	/* 0: watchdog off */
#define MP2762_CTRL1_TMR_EN		BIT(3)
#define MP2762_CTRL1_TMR_MASK		GENMASK(2, 1)	/* 5, 8, 12, 20 h */
#define MP2762_CTRL1_TMR_8H		1

#define MP2762_STATUS_CHG_MASK		GENMASK(3, 2)
#define MP2762_STATUS_VIN_PG		BIT(1)

#define MP2762_FAULT_WTD		BIT(7)
#define MP2762_FAULT_CHG_MASK		GENMASK(5, 4)
#define MP2762_FAULT_CHG_VIN_OVP	1
#define MP2762_FAULT_CHG_THERMAL	2
#define MP2762_FAULT_CHG_TIMER		3
#define MP2762_FAULT_BAT_OVP		BIT(3)

enum {
	MP2762_CHG_STAT_NONE,
	MP2762_CHG_STAT_PRE,
	MP2762_CHG_STAT_FAST,
	MP2762_CHG_STAT_DONE,
};

/*
 * Hard caps. The device tree and sysfs can only go below these. They are
 * the limits approved for plain 5 V/1 A charging on the Redmi Note 11 Pro+
 * 5G (2S pack, stock maximum 8.9 V); raise them only after a new review.
 * Nothing here detects the charger type, so the input limit must suit any
 * USB port.
 */
#define MP2762_FV_CAP_UV		8800000
#define MP2762_FV_MIN_UV		7425000
#define MP2762_FCC_CAP_UA		1000000
#define MP2762_ICL_CAP_UA		1000000
#define MP2762_ICL_MIN_UA		100000
#define MP2762_ITERM_MIN_UA		100000
#define MP2762_ITERM_MAX_UA		1500000
#define MP2762_IPRE_MAX_UA		900000

/* Safe fallbacks when the battery node doesn't give a value. */
#define MP2762_FV_DEFAULT_UV		8400000
#define MP2762_FCC_DEFAULT_UA		500000
#define MP2762_ICL_DEFAULT_UA		500000
#define MP2762_ITERM_DEFAULT_UA		200000
#define MP2762_IPRE_DEFAULT_UA		240000
#define MP2762_VINMIN_DEFAULT_UV	4500000
#define MP2762_VPRE_UV			6000000

/* Battery temperature window for charging, tenths of a degree C. */
#define MP2762_TEMP_MIN			100
#define MP2762_TEMP_MAX			450
#define MP2762_TEMP_HYST		20

/* Battery voltage (from the gauge) above FV that latches charging off. */
#define MP2762_VBAT_OVP_MARGIN_UV	100000

#define MP2762_POLL_INTERVAL		(10 * HZ)

struct mp2762 {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;	/* serializes register updates and state */

	u32 fv_uv, fcc_ua, iterm_ua, ipre_ua, icl_ua, vinmin_uv;

	bool inhibit;		/* charge_behaviour = inhibit-charge */
	bool temp_blocked;	/* outside the temperature window */
	bool no_temp;		/* no battery temperature available */
	bool ovp_latched;	/* gauge saw the battery above FV + margin */
	bool limits_bad;	/* limit registers could not be set */
	int last_temp;
};

static const struct regmap_config mp2762_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x30,
};

static u32 mp2762_steps(u32 val, u32 base, u32 step, u32 max_steps)
{
	/* round down: never program more than asked for */
	return min((val > base ? val - base : 0) / step, max_steps);
}

struct mp2762_field {
	u8 reg;
	u8 mask;
	u8 val;		/* already shifted into place */
};

static int mp2762_limit_fields(struct mp2762 *mp, struct mp2762_field *f)
{
	u32 icl = mp2762_steps(mp->icl_ua, 0, 50000, 127);
	int n = 0;

	f[n++] = (struct mp2762_field){ MP2762_REG_IINLIM0, MP2762_IINLIM_MASK,
		FIELD_PREP(MP2762_IINLIM_MASK, icl) };
	f[n++] = (struct mp2762_field){ MP2762_REG_IINLIM1, MP2762_IINLIM_MASK,
		FIELD_PREP(MP2762_IINLIM_MASK, icl) };
	f[n++] = (struct mp2762_field){ MP2762_REG_VINMIN, MP2762_VINMIN_MASK,
		FIELD_PREP(MP2762_VINMIN_MASK,
			   mp2762_steps(mp->vinmin_uv, 0, 100000, 255)) };
	f[n++] = (struct mp2762_field){ MP2762_REG_ICC, MP2762_ICC_MASK,
		FIELD_PREP(MP2762_ICC_MASK,
			   mp2762_steps(mp->fcc_ua, 0, 50000, 127)) };
	f[n++] = (struct mp2762_field){ MP2762_REG_IPRE_ITERM,
		MP2762_IPRE_MASK | MP2762_ITERM_MASK,
		FIELD_PREP(MP2762_IPRE_MASK,
			   mp2762_steps(mp->ipre_ua, 0, 60000, 15)) |
		FIELD_PREP(MP2762_ITERM_MASK,
			   mp2762_steps(mp->iterm_ua, 0, 100000, 15)) };
	f[n++] = (struct mp2762_field){ MP2762_REG_VBATT,
		MP2762_VBATT_MASK | MP2762_VRECHG_400MV,
		FIELD_PREP(MP2762_VBATT_MASK,
			   mp2762_steps(mp->fv_uv, MP2762_FV_MIN_UV, 25000, 63)) |
		MP2762_VRECHG_400MV };
	f[n++] = (struct mp2762_field){ MP2762_REG_IOTG_VPRE, MP2762_VPRE_MASK,
		FIELD_PREP(MP2762_VPRE_MASK,
			   mp2762_steps(MP2762_VPRE_UV, 5800000, 200000, 3)) };
	f[n++] = (struct mp2762_field){ MP2762_REG_CTRL1,
		MP2762_CTRL1_TERM_EN | MP2762_CTRL1_WTD_MASK |
		MP2762_CTRL1_TMR_EN | MP2762_CTRL1_TMR_MASK,
		MP2762_CTRL1_TERM_EN | MP2762_CTRL1_TMR_EN |
		FIELD_PREP(MP2762_CTRL1_TMR_MASK, MP2762_CTRL1_TMR_8H) };

	return n;
}

#define MP2762_MAX_FIELDS	8

static int mp2762_set_charging(struct mp2762 *mp, bool on)
{
	unsigned int val;
	int ret;

	ret = regmap_update_bits(mp->regmap, MP2762_REG_CTRL0,
				 MP2762_CTRL0_CHG_EN | MP2762_CTRL0_OTG_EN |
				 MP2762_CTRL0_SUSP_INPUT,
				 on ? MP2762_CTRL0_CHG_EN : 0);
	if (ret)
		return ret;

	ret = regmap_read(mp->regmap, MP2762_REG_CTRL0, &val);
	if (ret)
		return ret;
	if (!!(val & MP2762_CTRL0_CHG_EN) != on || (val & MP2762_CTRL0_OTG_EN))
		return -EIO;

	return 0;
}

/* true if every limit register holds what we want */
static bool mp2762_limits_ok(struct mp2762 *mp)
{
	struct mp2762_field f[MP2762_MAX_FIELDS];
	unsigned int val;
	int i, n;

	n = mp2762_limit_fields(mp, f);
	for (i = 0; i < n; i++) {
		if (regmap_read(mp->regmap, f[i].reg, &val))
			return false;
		if ((val & f[i].mask) != f[i].val)
			return false;
	}

	return true;
}

/* Turns charging off, programs all limits and reads them back. */
static int mp2762_apply_limits(struct mp2762 *mp)
{
	struct mp2762_field f[MP2762_MAX_FIELDS];
	int i, n, ret;

	ret = mp2762_set_charging(mp, false);
	if (ret)
		return ret;

	n = mp2762_limit_fields(mp, f);
	for (i = 0; i < n; i++) {
		ret = regmap_update_bits(mp->regmap, f[i].reg, f[i].mask,
					 f[i].val);
		if (ret)
			return ret;
	}

	return mp2762_limits_ok(mp) ? 0 : -EIO;
}

static int mp2762_read_adc(struct mp2762 *mp, u8 reg, int step_num,
			   int step_den, int *val)
{
	__le16 raw;
	int ret;

	ret = regmap_bulk_read(mp->regmap, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = (le16_to_cpu(raw) >> 6) * step_num / step_den;
	return 0;
}

static int mp2762_gauge_prop(struct mp2762 *mp, enum power_supply_property p,
			     int *val)
{
	union power_supply_propval pv;
	struct power_supply *gauge;
	int ret;

	/*
	 * Look the gauge up each time instead of keeping a reference: if its
	 * driver goes away, we see no gauge (and stop charging) rather than
	 * calling into a removed driver.
	 */
	gauge = power_supply_get_by_reference(dev_fwnode(mp->dev),
					      "mps,fuel-gauge");
	if (IS_ERR_OR_NULL(gauge))
		return -ENODEV;

	ret = power_supply_get_property(gauge, p, &pv);
	power_supply_put(gauge);
	if (ret)
		return ret;

	*val = pv.intval;
	return 0;
}

static void mp2762_update(struct mp2762 *mp)
{
	bool was_on, want, temp_ok;
	unsigned int ctrl0, fault;
	int temp, vbat, ret;

	if (regmap_read(mp->regmap, MP2762_REG_CTRL0, &ctrl0))
		return;
	was_on = ctrl0 & MP2762_CTRL0_CHG_EN;

	/* the chip resets its registers if VIN collapses: check every time */
	if (!mp2762_limits_ok(mp)) {
		if (!mp->limits_bad)
			dev_warn(mp->dev, "limit registers changed, reprogramming\n");
		ret = mp2762_apply_limits(mp);
		if (ret && !mp->limits_bad)
			dev_err(mp->dev, "cannot program limits: %d\n", ret);
		mp->limits_bad = ret != 0;
		was_on = false;
	}

	if (!regmap_read(mp->regmap, MP2762_REG_FAULT, &fault) && fault)
		dev_warn(mp->dev, "fault register 0x%02x\n", fault);

	ret = mp2762_gauge_prop(mp, POWER_SUPPLY_PROP_TEMP, &temp);
	if (ret) {
		if (!mp->no_temp)
			dev_warn(mp->dev, "no battery temperature (%d), not charging\n",
				 ret);
		mp->no_temp = true;
	} else {
		if (mp->no_temp)
			dev_info(mp->dev, "battery temperature available\n");
		mp->no_temp = false;
		mp->last_temp = temp;

		if (mp->temp_blocked)
			temp_ok = temp >= MP2762_TEMP_MIN + MP2762_TEMP_HYST &&
				  temp <= MP2762_TEMP_MAX - MP2762_TEMP_HYST;
		else
			temp_ok = temp >= MP2762_TEMP_MIN &&
				  temp <= MP2762_TEMP_MAX;
		if (temp_ok == mp->temp_blocked)
			dev_info(mp->dev, "battery at %d.%d C: charging %s\n",
				 temp / 10, abs(temp % 10),
				 temp_ok ? "allowed" : "blocked");
		mp->temp_blocked = !temp_ok;
	}

	if (!mp->ovp_latched &&
	    !mp2762_gauge_prop(mp, POWER_SUPPLY_PROP_VOLTAGE_NOW, &vbat) &&
	    vbat > (int)(mp->fv_uv + MP2762_VBAT_OVP_MARGIN_UV)) {
		dev_crit(mp->dev, "battery at %d uV, above %u uV: charging off until reload\n",
			 vbat, mp->fv_uv + MP2762_VBAT_OVP_MARGIN_UV);
		mp->ovp_latched = true;
	}

	want = !mp->inhibit && !mp->temp_blocked && !mp->no_temp &&
	       !mp->ovp_latched && !mp->limits_bad;

	ret = mp2762_set_charging(mp, want);
	if (ret) {
		dev_err(mp->dev, "cannot switch charging %s: %d\n",
			want ? "on" : "off", ret);
		/* a failed "on" must not leave it half on */
		if (want)
			mp2762_set_charging(mp, false);
		want = false;
	}

	if (want != was_on) {
		dev_info(mp->dev, "charging %s\n", want ? "enabled" : "disabled");
		power_supply_changed(mp->psy);
	}
}

static void mp2762_work(struct work_struct *work)
{
	struct mp2762 *mp = container_of(work, struct mp2762, work.work);

	mutex_lock(&mp->lock);
	mp2762_update(mp);
	mutex_unlock(&mp->lock);

	schedule_delayed_work(&mp->work, MP2762_POLL_INTERVAL);
}

static enum power_supply_property mp2762_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_PRECHARGE_CURRENT,
};

static int mp2762_psy_status(unsigned int status, unsigned int ctrl0)
{
	if (!(status & MP2762_STATUS_VIN_PG))
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (!(ctrl0 & MP2762_CTRL0_CHG_EN))
		return POWER_SUPPLY_STATUS_NOT_CHARGING;

	switch (FIELD_GET(MP2762_STATUS_CHG_MASK, status)) {
	case MP2762_CHG_STAT_PRE:
	case MP2762_CHG_STAT_FAST:
		return POWER_SUPPLY_STATUS_CHARGING;
	case MP2762_CHG_STAT_DONE:
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int mp2762_psy_charge_type(unsigned int status, unsigned int ctrl0)
{
	if (!(status & MP2762_STATUS_VIN_PG) || !(ctrl0 & MP2762_CTRL0_CHG_EN))
		return POWER_SUPPLY_CHARGE_TYPE_NONE;

	switch (FIELD_GET(MP2762_STATUS_CHG_MASK, status)) {
	case MP2762_CHG_STAT_PRE:
		return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case MP2762_CHG_STAT_FAST:
		return POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	default:
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	}
}

static int mp2762_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct mp2762 *mp = power_supply_get_drvdata(psy);
	unsigned int status, ctrl0, fault;
	int ret, adc;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = regmap_read(mp->regmap, MP2762_REG_STATUS, &status);
		if (!ret)
			ret = regmap_read(mp->regmap, MP2762_REG_CTRL0, &ctrl0);
		if (ret)
			return ret;
		break;
	default:
		break;
	}

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = !!(status & MP2762_STATUS_VIN_PG);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = mp2762_psy_status(status, ctrl0);
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = mp2762_psy_charge_type(status, ctrl0);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		ret = regmap_read(mp->regmap, MP2762_REG_FAULT, &fault);
		if (ret)
			return ret;
		mutex_lock(&mp->lock);
		if (fault & MP2762_FAULT_BAT_OVP || mp->ovp_latched)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if (FIELD_GET(MP2762_FAULT_CHG_MASK, fault) ==
			 MP2762_FAULT_CHG_VIN_OVP)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if (FIELD_GET(MP2762_FAULT_CHG_MASK, fault) ==
			 MP2762_FAULT_CHG_THERMAL)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (FIELD_GET(MP2762_FAULT_CHG_MASK, fault) ==
			 MP2762_FAULT_CHG_TIMER)
			val->intval = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
		else if (mp->temp_blocked && mp->last_temp < MP2762_TEMP_MIN)
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (mp->temp_blocked)
			val->intval = POWER_SUPPLY_HEALTH_HOT;
		else if (fault & MP2762_FAULT_WTD)
			val->intval = POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		mutex_unlock(&mp->lock);
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		val->intval = mp->inhibit ?
			POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE :
			POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		/* VBUS, 25 mV/LSB */
		ret = mp2762_read_adc(mp, MP2762_REG_ADC_VBUS, 25000, 1, &adc);
		if (ret)
			return ret;
		val->intval = adc;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* IBUS, 6.25 mA/LSB */
		ret = mp2762_read_adc(mp, MP2762_REG_ADC_IBUS, 6250, 1, &adc);
		if (ret)
			return ret;
		val->intval = adc;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = mp->icl_ua;
		break;
	case POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT:
		val->intval = mp->vinmin_uv;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = mp->fcc_ua;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = mp->fv_uv;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		val->intval = mp->iterm_ua;
		break;
	case POWER_SUPPLY_PROP_PRECHARGE_CURRENT:
		val->intval = mp->ipre_ua;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int mp2762_set_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       const union power_supply_propval *val)
{
	struct mp2762 *mp = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&mp->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		mp->icl_ua = clamp_t(int, val->intval, MP2762_ICL_MIN_UA,
				     MP2762_ICL_CAP_UA);
		/* the next update sees the change and reprograms safely */
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		if (val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO)
			mp->inhibit = false;
		else if (val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE)
			mp->inhibit = true;
		else
			ret = -EINVAL;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	if (!ret)
		mp2762_update(mp);
	mutex_unlock(&mp->lock);

	return ret;
}

static int mp2762_property_is_writeable(struct power_supply *psy,
					enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT ||
	       psp == POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR;
}

static const struct power_supply_desc mp2762_desc = {
	.name = "mp2762-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = mp2762_props,
	.num_properties = ARRAY_SIZE(mp2762_props),
	.get_property = mp2762_get_property,
	.set_property = mp2762_set_property,
	.property_is_writeable = mp2762_property_is_writeable,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE),
};

static u32 mp2762_pick(int dt_val, u32 def, u32 lo, u32 hi)
{
	return clamp_t(u32, dt_val > 0 ? dt_val : def, lo, hi);
}

static void mp2762_read_limits(struct mp2762 *mp)
{
	struct power_supply_battery_info *bi = NULL;
	u32 icl = MP2762_ICL_DEFAULT_UA, vinmin = MP2762_VINMIN_DEFAULT_UV;
	int fv = -1, fcc = -1, iterm = -1, ipre = -1;

	if (!power_supply_get_battery_info(mp->psy, &bi)) {
		fv = bi->constant_charge_voltage_max_uv;
		fcc = bi->constant_charge_current_max_ua;
		iterm = bi->charge_term_current_ua;
		ipre = bi->precharge_current_ua;
	} else {
		dev_warn(mp->dev, "no monitored-battery, using minimal limits\n");
	}

	device_property_read_u32(mp->dev, "input-current-limit-microamp", &icl);
	device_property_read_u32(mp->dev, "input-voltage-limit-microvolt",
				 &vinmin);

	mp->fv_uv = mp2762_pick(fv, MP2762_FV_DEFAULT_UV, MP2762_FV_MIN_UV,
				MP2762_FV_CAP_UV);
	mp->fcc_ua = mp2762_pick(fcc, MP2762_FCC_DEFAULT_UA, 100000,
				 MP2762_FCC_CAP_UA);
	mp->iterm_ua = mp2762_pick(iterm, MP2762_ITERM_DEFAULT_UA,
				   MP2762_ITERM_MIN_UA, MP2762_ITERM_MAX_UA);
	mp->ipre_ua = mp2762_pick(ipre, MP2762_IPRE_DEFAULT_UA, 60000,
				  MP2762_IPRE_MAX_UA);
	mp->icl_ua = clamp_t(u32, icl, MP2762_ICL_MIN_UA, MP2762_ICL_CAP_UA);
	mp->vinmin_uv = clamp_t(u32, vinmin, 3900000, 5000000);
}

static void mp2762_stop(void *data)
{
	struct mp2762 *mp = data;

	cancel_delayed_work_sync(&mp->work);
	mutex_lock(&mp->lock);
	if (mp2762_set_charging(mp, false))
		dev_err(mp->dev, "cannot switch charging off\n");
	mutex_unlock(&mp->lock);
}

static int mp2762_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config cfg = {};
	struct mp2762 *mp;
	int ret;

	mp = devm_kzalloc(dev, sizeof(*mp), GFP_KERNEL);
	if (!mp)
		return -ENOMEM;

	mp->dev = dev;
	ret = devm_mutex_init(dev, &mp->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&mp->work, mp2762_work);
	i2c_set_clientdata(client, mp);

	mp->regmap = devm_regmap_init_i2c(client, &mp2762_regmap_config);
	if (IS_ERR(mp->regmap))
		return dev_err_probe(dev, PTR_ERR(mp->regmap),
				     "cannot init regmap\n");

	/* charging and OTG off until limits and temperature are checked */
	ret = mp2762_set_charging(mp, false);
	if (ret)
		return dev_err_probe(dev, ret, "cannot switch charging off\n");

	cfg.drv_data = mp;
	cfg.fwnode = dev_fwnode(dev);
	mp->psy = devm_power_supply_register(dev, &mp2762_desc, &cfg);
	if (IS_ERR(mp->psy))
		return dev_err_probe(dev, PTR_ERR(mp->psy),
				     "cannot register power supply\n");

	mp2762_read_limits(mp);
	dev_info(dev, "limits: FV %u uV, FCC %u uA, ICL %u uA, VINMIN %u uV, ITERM %u uA, precharge %u uA\n",
		 mp->fv_uv, mp->fcc_ua, mp->icl_ua, mp->vinmin_uv,
		 mp->iterm_ua, mp->ipre_ua);

	ret = mp2762_apply_limits(mp);
	if (ret)
		return dev_err_probe(dev, ret, "cannot program limits\n");

	ret = devm_add_action_or_reset(dev, mp2762_stop, mp);
	if (ret)
		return ret;

	schedule_delayed_work(&mp->work, 0);
	return 0;
}

static void mp2762_shutdown(struct i2c_client *client)
{
	struct mp2762 *mp = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&mp->work);
	mutex_lock(&mp->lock);
	mp2762_set_charging(mp, false);
	mutex_unlock(&mp->lock);
}

static const struct of_device_id mp2762_of_match[] = {
	{ .compatible = "mps,mp2762" },
	{ }
};
MODULE_DEVICE_TABLE(of, mp2762_of_match);

static const struct i2c_device_id mp2762_id[] = {
	{ "mp2762" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mp2762_id);

static struct i2c_driver mp2762_driver = {
	.driver = {
		.name = "mp2762-charger",
		.of_match_table = mp2762_of_match,
	},
	.probe = mp2762_probe,
	.shutdown = mp2762_shutdown,
	.id_table = mp2762_id,
};
module_i2c_driver(mp2762_driver);

MODULE_DESCRIPTION("MPS MP2762 two-cell buck-boost charger");
MODULE_LICENSE("GPL");
