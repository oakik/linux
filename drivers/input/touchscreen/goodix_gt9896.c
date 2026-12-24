// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix GT9896 ("Yellowstone" register layout) touchscreen driver
 *
 * Register map and event format from Goodix's vendor gtx8 driver and the
 * GT9896 configuration package shipped with the Xiaomi Redmi Note 11 Pro+
 * 5G, as decoded by Ac1d1x during their pissarro bring-up.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <drm/drm_panel.h>

#define GT9896_REG_PID		0x4022
#define GT9896_REG_COMMAND	0x4160
#define GT9896_REG_ESD		0x4166
#define GT9896_REG_EVENT	0x4180

#define GT9896_PID		"9896"
#define GT9896_PID_LEN		4

#define GT9896_CMD_SLEEP	0x05

#define GT9896_HEAD_LEN		8
#define GT9896_CONTACT_LEN	8
#define GT9896_CSUM_LEN		2
#define GT9896_MAX_CONTACTS	10

#define GT9896_EVENT_TOUCH	BIT(7)
#define GT9896_EVENT_REQUEST	BIT(6)
#define GT9896_EVENT_GESTURE	BIT(5)

#define GT9896_POWER_ON_DELAY_US	100
#define GT9896_POWER_OFF_DELAY_US	5000
#define GT9896_RESET_LOW_US		2000
#define GT9896_BOOT_DELAY_MS		100

struct gt9896 {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties props;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
	struct drm_panel_follower follower;
	struct work_struct wake_work;
	bool asleep;
};

static int gt9896_read(struct gt9896 *ts, u16 reg, void *buf, size_t len)
{
	u8 addr[2];
	struct i2c_msg msgs[] = {
		{
			.addr = ts->client->addr,
			.len = sizeof(addr),
			.buf = addr,
		}, {
			.addr = ts->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	put_unaligned_be16(reg, addr);
	ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret == ARRAY_SIZE(msgs))
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int gt9896_write_u8(struct gt9896 *ts, u16 reg, u8 val)
{
	u8 buf[3];
	int ret;

	put_unaligned_be16(reg, buf);
	buf[2] = val;
	ret = i2c_master_send(ts->client, buf, sizeof(buf));
	if (ret == sizeof(buf))
		return 0;
	return ret < 0 ? ret : -EIO;
}

/* Sum of all bytes but the last two, minus the last two as a be16. */
static bool gt9896_csum_ok(const u8 *data, size_t len)
{
	u16 sum = 0;
	size_t i;

	for (i = 0; i < len - GT9896_CSUM_LEN; i++)
		sum += data[i];

	return sum == get_unaligned_be16(&data[len - GT9896_CSUM_LEN]);
}

static void gt9896_report(struct gt9896 *ts, const u8 *contacts, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		const u8 *c = &contacts[i * GT9896_CONTACT_LEN];
		int id = c[0] >> 4;

		if (id >= GT9896_MAX_CONTACTS)
			continue;

		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->props,
				       get_unaligned_be16(&c[2]),
				       get_unaligned_be16(&c[4]), true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR,
				 get_unaligned_be16(&c[6]));
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static irqreturn_t gt9896_irq(int irq, void *data)
{
	struct gt9896 *ts = data;
	u8 buf[GT9896_HEAD_LEN + GT9896_MAX_CONTACTS * GT9896_CONTACT_LEN +
	       GT9896_CSUM_LEN];
	u8 *contacts = &buf[GT9896_HEAD_LEN];
	int n, len, ret;

	/* The head plus one contact covers the common one-finger case. */
	ret = gt9896_read(ts, GT9896_REG_EVENT, buf,
			  GT9896_HEAD_LEN + GT9896_CONTACT_LEN + GT9896_CSUM_LEN);
	if (ret) {
		dev_err_ratelimited(&ts->client->dev,
				    "failed to read event: %d\n", ret);
		return IRQ_HANDLED;
	}

	if (!(buf[0] & GT9896_EVENT_TOUCH)) {
		/* request/gesture events are not used; acknowledge them */
		if (buf[0] & (GT9896_EVENT_REQUEST | GT9896_EVENT_GESTURE))
			dev_dbg(&ts->client->dev, "event %#04x ignored\n", buf[0]);
		goto clear;
	}

	if (!gt9896_csum_ok(buf, GT9896_HEAD_LEN)) {
		dev_dbg(&ts->client->dev, "bad head %*ph\n", GT9896_HEAD_LEN, buf);
		goto clear;
	}

	n = buf[2] & 0x0f;
	if (n > GT9896_MAX_CONTACTS) {
		dev_dbg(&ts->client->dev, "bad contact count %d\n", n);
		goto clear;
	}

	len = n * GT9896_CONTACT_LEN + GT9896_CSUM_LEN;
	if (n > 1) {
		ret = gt9896_read(ts, GT9896_REG_EVENT + GT9896_HEAD_LEN,
				  contacts, len);
		if (ret)
			goto clear;
	}

	if (n && !gt9896_csum_ok(contacts, len)) {
		dev_dbg(&ts->client->dev, "bad contact checksum\n");
		goto clear;
	}

	gt9896_report(ts, contacts, n);

clear:
	gt9896_write_u8(ts, GT9896_REG_EVENT, 0);
	return IRQ_HANDLED;
}

static void gt9896_reset(struct gt9896 *ts)
{
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(GT9896_RESET_LOW_US, 2 * GT9896_RESET_LOW_US);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(GT9896_BOOT_DELAY_MS);
}

static int gt9896_power_on(struct gt9896 *ts)
{
	int ret;

	/* reset held from probe; analog (vdd) first, as the vendor driver */
	ret = regulator_enable(ts->supplies[0].consumer);
	if (ret)
		return ret;
	usleep_range(GT9896_POWER_ON_DELAY_US, 2 * GT9896_POWER_ON_DELAY_US);

	ret = regulator_enable(ts->supplies[1].consumer);
	if (ret) {
		regulator_disable(ts->supplies[0].consumer);
		return ret;
	}

	gt9896_reset(ts);

	return 0;
}

/* analog (vdd) first here too, as the vendor driver */
static void gt9896_power_off(struct gt9896 *ts)
{
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	regulator_disable(ts->supplies[0].consumer);
	usleep_range(GT9896_POWER_OFF_DELAY_US, GT9896_POWER_OFF_DELAY_US + 1000);
	regulator_disable(ts->supplies[1].consumer);
}

static void gt9896_power_off_action(void *data)
{
	struct gt9896 *ts = data;

	if (!ts->asleep)
		gt9896_power_off(ts);
}

static int gt9896_input_init(struct gt9896 *ts)
{
	struct device *dev = &ts->client->dev;
	int ret;

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "Goodix GT9896 Touchscreen";
	ts->input->phys = "input/ts";
	ts->input->id.bustype = BUS_I2C;
	ts->input->id.vendor = 0x0416;
	ts->input->id.product = 0x9896;

	input_set_capability(ts->input, EV_ABS, ABS_MT_POSITION_X);
	input_set_capability(ts->input, EV_ABS, ABS_MT_POSITION_Y);
	/* contact size, unscaled (seen up to ~6500 for a flat thumb) */
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, U16_MAX, 0, 0);

	touchscreen_parse_properties(ts->input, true, &ts->props);
	if (!ts->props.max_x || !ts->props.max_y)
		return dev_err_probe(dev, -EINVAL,
				     "touchscreen-size-x/-y are required\n");

	ret = input_mt_init_slots(ts->input, GT9896_MAX_CONTACTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	return input_register_device(ts->input);
}

/* Command byte, be16 argument (0), be16 sum of the three bytes before it. */
static int gt9896_send_sleep(struct gt9896 *ts)
{
	u8 buf[7] = {};
	int ret;

	put_unaligned_be16(GT9896_REG_COMMAND, buf);
	buf[2] = GT9896_CMD_SLEEP;
	put_unaligned_be16(GT9896_CMD_SLEEP, &buf[5]);
	ret = i2c_master_send(ts->client, buf, sizeof(buf));
	if (ret == sizeof(buf))
		return 0;
	return ret < 0 ? ret : -EIO;
}

/* The controller takes 100 ms to start: don't hold up the panel. */
static void gt9896_wake_work(struct work_struct *work)
{
	struct gt9896 *ts = container_of(work, struct gt9896, wake_work);
	int ret;

	pinctrl_pm_select_default_state(&ts->client->dev);
	ret = gt9896_power_on(ts);
	if (ret) {
		/* still off; the next panel enable tries again */
		dev_err(&ts->client->dev, "failed to power on: %d\n", ret);
		return;
	}
	gt9896_write_u8(ts, GT9896_REG_ESD, 0);
	ts->asleep = false;
	enable_irq(ts->client->irq);
}

static int gt9896_panel_enabled(struct drm_panel_follower *follower)
{
	struct gt9896 *ts = container_of(follower, struct gt9896, follower);

	/* the first call finds the controller awake from probe */
	if (ts->asleep)
		schedule_work(&ts->wake_work);

	return 0;
}

static int gt9896_panel_disabling(struct drm_panel_follower *follower)
{
	struct gt9896 *ts = container_of(follower, struct gt9896, follower);
	int ret;

	flush_work(&ts->wake_work);
	if (ts->asleep)
		return 0;

	disable_irq(ts->client->irq);
	/* lift all contacts */
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	ret = gt9896_send_sleep(ts);
	if (ret)
		dev_warn(&ts->client->dev, "failed to enter sleep: %d\n", ret);
	gt9896_power_off(ts);
	/* the interrupt line has no driver now: pull it down */
	pinctrl_pm_select_sleep_state(&ts->client->dev);
	ts->asleep = true;

	return 0;
}

static const struct drm_panel_follower_funcs gt9896_follower_funcs = {
	.panel_enabled = gt9896_panel_enabled,
	.panel_disabling = gt9896_panel_disabling,
};

static void gt9896_cancel_wake(void *data)
{
	struct gt9896 *ts = data;

	cancel_work_sync(&ts->wake_work);
}

static int gt9896_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	char pid[GT9896_PID_LEN];
	struct gt9896 *ts;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	i2c_set_clientdata(client, ts);

	ts->supplies[0].supply = "vdd";
	ts->supplies[1].supply = "vddio";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies),
				      ts->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	ts->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to get reset gpio\n");

	ret = gt9896_power_on(ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on\n");
	ret = devm_add_action_or_reset(dev, gt9896_power_off_action, ts);
	if (ret)
		return ret;

	ret = gt9896_read(ts, GT9896_REG_PID, pid, sizeof(pid));
	if (ret)
		return dev_err_probe(dev, ret, "chip does not respond\n");
	if (memcmp(pid, GT9896_PID, GT9896_PID_LEN))
		return dev_err_probe(dev, -ENODEV, "unexpected product id %*ph\n",
				     GT9896_PID_LEN, pid);

	/* the vendor driver clears the ESD register after every reset */
	gt9896_write_u8(ts, GT9896_REG_ESD, 0);

	ret = gt9896_input_init(ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set up input device\n");

	ret = devm_request_threaded_irq(dev, client->irq, NULL, gt9896_irq,
					IRQF_ONESHOT, "gt9896", ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	INIT_WORK(&ts->wake_work, gt9896_wake_work);
	if (drm_is_panel_follower(dev)) {
		ret = devm_add_action_or_reset(dev, gt9896_cancel_wake, ts);
		if (ret)
			return ret;
		ts->follower.funcs = &gt9896_follower_funcs;
		ret = devm_drm_panel_add_follower(dev, &ts->follower);
		if (ret)
			return dev_err_probe(dev, ret, "failed to follow the panel\n");
	}

	dev_info(dev, "GT9896 ready\n");
	return 0;
}

static const struct i2c_device_id gt9896_id[] = {
	{ "gt9896" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gt9896_id);

static const struct of_device_id gt9896_of_match[] = {
	{ .compatible = "goodix,gt9896" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9896_of_match);

static struct i2c_driver gt9896_driver = {
	.driver = {
		.name = "goodix-gt9896",
		.of_match_table = gt9896_of_match,
	},
	.probe = gt9896_probe,
	.id_table = gt9896_id,
};
module_i2c_driver(gt9896_driver);

MODULE_DESCRIPTION("Goodix GT9896 touchscreen driver");
MODULE_LICENSE("GPL");
