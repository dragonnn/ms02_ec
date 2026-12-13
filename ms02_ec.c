// SPDX-License-Identifier: GPL-2.0-only
// Hardware monitoring for the Minisforum MS-02 Ultra.

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define MS02_EC_PATH	"\\_SB.PC00.LPCB.H_EC"
#define MS02_FAN	0xd5
#define MS02_TEMP	0xdd

#define MS02_CMD	0x6c
#define MS02_DATA	0x68
#define MS02_IBF	BIT(1)
#define MS02_OBF	BIT(0)
#define MS02_AUTO	2

static bool pwm = true;
module_param(pwm, bool, 0444);
MODULE_PARM_DESC(pwm, "Expose per-fan control (default on, set to 0 for monitoring only)");

static u8 min_pwm = 77;
module_param(min_pwm, byte, 0444);
MODULE_PARM_DESC(min_pwm, "Minimum manual duty on the 0-255 scale (default 77)");

static const struct dmi_system_id ms02_dmi[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "MS-02-Ultra"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "ARWSA"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "1.06"),
		},
	},
	{}
};
MODULE_DEVICE_TABLE(dmi, ms02_dmi);

struct ms02_sensor {
	const char *label;
	u8 index;
};

static const struct ms02_sensor ms02_fans[] = {
	{ "CPU Fan",  0x18 },
	{ "SYS Fan1", 0x16 },
	{ "SYS Fan2", 0x14 },
};

static const struct ms02_sensor ms02_temps[] = {
	{ "CPU",    0x20 },
	{ "System", 0x21 },
};

struct ms02_sample {
	unsigned long updated;
	int value;
	bool valid;
};

struct ms02_pwm {
	u8 enable;
	u8 duty;
	bool retry;
};

struct ms02_data {
	struct device *dev;
	struct delayed_work guard;
	struct ms02_pwm pwm[ARRAY_SIZE(ms02_fans)];
	bool paused;
	acpi_handle ec;
	struct mutex lock; /* Protect the cache and multi-byte reads. */
	struct ms02_sample fans[ARRAY_SIZE(ms02_fans)];
	struct ms02_sample temps[ARRAY_SIZE(ms02_temps)];
};

/*
 * The firmware's EC2R method takes PMMT and performs the command/index
 * exchange on 0x6c/0x68. These indices are separate from ACPI EC RAM.
 */
static int ms02_query(struct ms02_data *data, u8 command, u8 index)
{
	union acpi_object args[] = {
		{ .integer = { .type = ACPI_TYPE_INTEGER, .value = command } },
		{ .integer = { .type = ACPI_TYPE_INTEGER, .value = index } },
	};
	struct acpi_object_list input = { ARRAY_SIZE(args), args };
	unsigned long long result;
	acpi_status status;

	status = acpi_evaluate_integer(data->ec, "EC2R", &input, &result);
	if (ACPI_FAILURE(status) || result > U8_MAX)
		return -EIO;

	return result;
}

static int ms02_rpm(struct ms02_data *data, u8 index)
{
	int hi, lo, check, rpm;

	/* Setup reads high first. Recheck it in case the low byte wrapped. */
	hi = ms02_query(data, MS02_FAN, index + 1);
	if (hi < 0)
		return hi;

	for (int attempt = 0; attempt < 2; attempt++) {
		lo = ms02_query(data, MS02_FAN, index);
		if (lo < 0)
			return lo;
		check = ms02_query(data, MS02_FAN, index + 1);
		if (check < 0)
			return check;
		if (hi == check) {
			rpm = (hi << 8) | lo;
			return rpm == 0 || rpm == U16_MAX ? -ENODATA : rpm;
		}
		hi = check;
	}

	return -EAGAIN;
}

/*
 * EC2W cannot send a third byte. Serialize the entire operation with the
 * same ACPI mutex used by EC2R and EC2W. Never consume a pending reply.
 */
static int ms02_wait_input(void)
{
	u8 status;
	int ret;

	ret = read_poll_timeout(inb, status, !(status & MS02_IBF) ||
				(status & MS02_OBF), 50, 20000, false, MS02_CMD);
	if (ret)
		return ret;
	return status & MS02_OBF ? -EBUSY : 0;
}

static int ms02_send(u8 index, u8 value)
{
	int ret;

	ret = ms02_wait_input();
	if (ret)
		return ret;
	outb(MS02_FAN, MS02_CMD);
	ret = ms02_wait_input();
	if (ret)
		return ret;
	outb(index, MS02_DATA);
	ret = ms02_wait_input();
	if (ret)
		return ret;
	outb(value, MS02_DATA);
	return ms02_wait_input();
}

/* enable follows hwmon (0 full, 1 manual, 2 auto). EC mode 2 is fixed. */
static int ms02_apply(struct ms02_data *data, int channel, u8 enable, u8 duty)
{
	struct ms02_pwm *fan = &data->pwm[channel];
	u8 base = 0x20 + channel * 0x10;
	int ret = 0;

	lockdep_assert_held(&data->lock);
	if (ACPI_FAILURE(acpi_acquire_mutex(data->ec, "PMMT", 100)))
		return -EBUSY;

	/* Program duty before switching mode. A partial write needs cleanup. */
	if (enable != MS02_AUTO)
		ret = ms02_send(base + 1, DIV_ROUND_CLOSEST(duty * 200, 255));
	if (!ret && (enable == MS02_AUTO || fan->enable == MS02_AUTO || fan->retry))
		ret = ms02_send(base, enable == MS02_AUTO ? 0 : 2);

	acpi_release_mutex(data->ec, "PMMT");
	if (ret) {
		fan->retry = true;
		return ret;
	}

	fan->enable = enable;
	fan->duty = duty;
	fan->retry = false;
	data->fans[channel].valid = false;
	return 0;
}

static bool ms02_active(struct ms02_pwm *fan)
{
	return fan->enable != MS02_AUTO || fan->retry;
}

static int ms02_restore(struct ms02_data *data, int channel)
{
	struct ms02_pwm *fan = &data->pwm[channel];
	int ret;

	if (!ms02_active(fan)) {
		fan->duty = 255;
		return 0;
	}

	ret = ms02_apply(data, channel, MS02_AUTO, 255);
	if (ret) {
		fan->retry = true;
		dev_err_ratelimited(data->dev, "fan%d Auto restore failed (%d)\n",
				    channel + 1, ret);
	}
	return ret;
}

static bool ms02_hot(struct ms02_data *data)
{
	int cpu = ms02_query(data, MS02_TEMP, ms02_temps[0].index);
	int system = ms02_query(data, MS02_TEMP, ms02_temps[1].index);

	return cpu <= 0 || cpu >= 85 || system <= 0 || system >= 70;
}

/* A fixed EC setting can outlive the daemon that requested it. */
static void ms02_guard(struct work_struct *work)
{
	struct ms02_data *data = container_of(to_delayed_work(work),
					      struct ms02_data, guard);
	bool hot, again = false;

	mutex_lock(&data->lock);
	if (data->paused)
		goto out;

	hot = ms02_hot(data);
	for (int i = 0; i < ARRAY_SIZE(data->pwm); i++) {
		struct ms02_pwm *fan = &data->pwm[i];

		if (!ms02_active(fan))
			continue;
		if (fan->retry || hot || ms02_rpm(data, ms02_fans[i].index) <= 0) {
			dev_warn_ratelimited(data->dev,
					     "fan%d safety check failed, requesting Auto\n", i + 1);
			ms02_restore(data, i);
		}
		again |= ms02_active(fan);
	}
	if (again)
		schedule_delayed_work(&data->guard, HZ);
out:
	mutex_unlock(&data->lock);
}

static int ms02_write(struct device *dev, enum hwmon_sensor_types type,
		      u32 attr, int channel, long val)
{
	struct ms02_data *data = dev_get_drvdata(dev);
	struct ms02_pwm *fan;
	int ret = 0;
	u8 enable, duty;

	if (!pwm || type != hwmon_pwm)
		return -EOPNOTSUPP;

	fan = &data->pwm[channel];
	mutex_lock(&data->lock);
	if (data->paused) {
		ret = -EBUSY;
		goto out;
	}

	enable = fan->enable;
	duty = fan->duty;
	if (attr == hwmon_pwm_enable && val == MS02_AUTO) {
		ret = ms02_restore(data, channel);
		goto out;
	}
	if (fan->retry) {
		ret = -EIO;
		goto out;
	}
	if (attr == hwmon_pwm_enable && (val == 0 || val == 1)) {
		enable = val;
		if (enable == 0)
			duty = 255;
	} else if (attr == hwmon_pwm_input && val >= 0 && val <= 255) {
		duty = max_t(long, val, min_pwm);
		if (enable == MS02_AUTO) {
			/* Allow clients to set a duty before selecting manual. */
			fan->duty = duty;
			goto out;
		}
		if (enable == 0) {
			ret = -EBUSY;
			goto out;
		}
	} else {
		ret = -EINVAL;
		goto out;
	}

	if (enable == fan->enable && duty == fan->duty)
		goto out;
	if (fan->enable == MS02_AUTO && ms02_hot(data)) {
		ret = -EBUSY;
		goto out;
	}

	ret = ms02_apply(data, channel, enable, duty);
out:
	if (!data->paused && ms02_active(fan))
		schedule_delayed_work(&data->guard, HZ);
	mutex_unlock(&data->lock);
	return ret;
}

static umode_t ms02_visible(const void *drvdata, enum hwmon_sensor_types type,
			    u32 attr, int channel)
{
	if (type == hwmon_pwm)
		return pwm ? 0644 : 0;
	return 0444;
}

static int ms02_read(struct device *dev, enum hwmon_sensor_types type,
		     u32 attr, int channel, long *val)
{
	struct ms02_data *data = dev_get_drvdata(dev);
	struct ms02_sample *sample;
	int value;

	if (type == hwmon_pwm) {
		struct ms02_pwm *fan = &data->pwm[channel];

		mutex_lock(&data->lock);
		*val = attr == hwmon_pwm_enable ? fan->enable : fan->duty;
		value = fan->retry ? -EIO : 0;
		mutex_unlock(&data->lock);
		return value;
	}

	if (type == hwmon_fan && attr == hwmon_fan_input)
		sample = &data->fans[channel];
	else if (type == hwmon_temp && attr == hwmon_temp_input)
		sample = &data->temps[channel];
	else
		return -EOPNOTSUPP;

	mutex_lock(&data->lock);
	if (!sample->valid || time_after_eq(jiffies, sample->updated + HZ)) {
		if (type == hwmon_fan) {
			value = ms02_rpm(data, ms02_fans[channel].index);
		} else {
			value = ms02_query(data, MS02_TEMP, ms02_temps[channel].index);
			if (value == 0 || value == U8_MAX)
				value = -ENODATA;
			if (value > 0)
				value *= 1000;
		}

		/* Cache errors too, so rapid polling cannot hammer a failing EC. */
		sample->value = value;
		sample->updated = jiffies;
		sample->valid = true;
	}
	value = sample->value;
	mutex_unlock(&data->lock);

	if (value < 0)
		return value;
	*val = value;
	return 0;
}

static int ms02_read_string(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, const char **str)
{
	if (type == hwmon_fan && attr == hwmon_fan_label)
		*str = ms02_fans[channel].label;
	else if (type == hwmon_temp && attr == hwmon_temp_label)
		*str = ms02_temps[channel].label;
	else
		return -EOPNOTSUPP;

	return 0;
}

static const struct hwmon_ops ms02_ops = {
	.is_visible = ms02_visible,
	.write = ms02_write,
	.read = ms02_read,
	.read_string = ms02_read_string,
};

#define MS02_PWM_ATTRS	(HWMON_PWM_INPUT | HWMON_PWM_ENABLE)
#define MS02_FAN_ATTRS	(HWMON_F_INPUT | HWMON_F_LABEL)
#define MS02_TEMP_ATTRS	(HWMON_T_INPUT | HWMON_T_LABEL)

static const struct hwmon_channel_info * const ms02_info[] = {
	HWMON_CHANNEL_INFO(fan, MS02_FAN_ATTRS, MS02_FAN_ATTRS, MS02_FAN_ATTRS),
	HWMON_CHANNEL_INFO(pwm, MS02_PWM_ATTRS, MS02_PWM_ATTRS, MS02_PWM_ATTRS),
	HWMON_CHANNEL_INFO(temp, MS02_TEMP_ATTRS, MS02_TEMP_ATTRS),
	NULL
};

static const struct hwmon_chip_info ms02_chip = {
	.ops = &ms02_ops,
	.info = ms02_info,
};

static int ms02_pause(struct ms02_data *data)
{
	int ret = 0;

	mutex_lock(&data->lock);
	data->paused = true;
	mutex_unlock(&data->lock);
	cancel_delayed_work_sync(&data->guard);

	mutex_lock(&data->lock);
	for (int i = 0; i < ARRAY_SIZE(data->pwm); i++)
		if (ms02_restore(data, i))
			ret = -EIO;
	mutex_unlock(&data->lock);
	return ret;
}

static void ms02_cleanup(void *arg)
{
	struct ms02_data *data = arg;

	if (ms02_pause(data))
		ms02_pause(data);
}

static void ms02_shutdown(struct platform_device *pdev)
{
	ms02_cleanup(platform_get_drvdata(pdev));
}

static int ms02_resume(struct device *dev)
{
	struct ms02_data *data = dev_get_drvdata(dev);

	mutex_lock(&data->lock);
	data->paused = false;
	for (int i = 0; i < ARRAY_SIZE(data->pwm); i++)
		if (ms02_active(&data->pwm[i]))
			schedule_delayed_work(&data->guard, 0);
	mutex_unlock(&data->lock);
	return 0;
}

static int ms02_suspend(struct device *dev)
{
	int ret = ms02_pause(dev_get_drvdata(dev));

	if (ret)
		ms02_resume(dev);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ms02_pm, ms02_suspend, ms02_resume);

static int ms02_pwm_init(struct ms02_data *data)
{
	struct device *dev = data->dev;
	acpi_handle handle;

	if (!dmi_match(DMI_EC_FIRMWARE_RELEASE, "0.19") ||
	    ACPI_FAILURE(acpi_get_handle(data->ec, "PMMT", &handle)))
		return dev_err_probe(dev, -ENODEV, "PWM requires EC 0.19 and PMMT\n");

	if (!devm_request_region(dev, MS02_CMD, 1, KBUILD_MODNAME) ||
	    !devm_request_region(dev, MS02_DATA, 1, KBUILD_MODNAME))
		return dev_err_probe(dev, -EBUSY, "EC mailbox in use\n");

	return devm_add_action_or_reset(dev, ms02_cleanup, data);
}

static int __init ms02_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ms02_data *data;
	struct device *hwmon;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	if (ACPI_FAILURE(acpi_get_handle(NULL, MS02_EC_PATH, &data->ec)) ||
	    !acpi_has_method(data->ec, "EC2R"))
		return dev_err_probe(dev, -ENODEV, "Missing ACPI " MS02_EC_PATH ".EC2R\n");

	data->dev = dev;
	platform_set_drvdata(pdev, data);
	mutex_init(&data->lock);
	INIT_DELAYED_WORK(&data->guard, ms02_guard);
	for (int i = 0; i < ARRAY_SIZE(data->pwm); i++) {
		data->pwm[i].enable = MS02_AUTO;
		data->pwm[i].duty = 255;
	}
	if (pwm) {
		ret = ms02_pwm_init(data);
		if (ret)
			return ret;
	}

	hwmon = devm_hwmon_device_register_with_info(dev, KBUILD_MODNAME, data,
						    &ms02_chip, NULL);
	return PTR_ERR_OR_ZERO(hwmon);
}

static struct platform_driver ms02_driver = {
	.driver = {
		.name = KBUILD_MODNAME,
		.pm = pm_sleep_ptr(&ms02_pm),
	},
	.shutdown = ms02_shutdown,
};

static struct platform_device *ms02_device;

static int __init ms02_init(void)
{
	if (!dmi_check_system(ms02_dmi))
		return -ENODEV;

	ms02_device = platform_create_bundle(&ms02_driver, ms02_probe, NULL, 0, NULL, 0);
	return PTR_ERR_OR_ZERO(ms02_device);
}
module_init(ms02_init);

static void __exit ms02_exit(void)
{
	platform_device_unregister(ms02_device);
	platform_driver_unregister(&ms02_driver);
}
module_exit(ms02_exit);

MODULE_DESCRIPTION("Minisforum MS-02 Ultra EC fan and temperature monitor");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.2.1");
