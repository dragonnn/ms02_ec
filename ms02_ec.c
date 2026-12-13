// SPDX-License-Identifier: GPL-2.0-only
// Read-only hardware monitoring for the Minisforum MS-02 Ultra.

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#define MS02_EC_PATH	"\\_SB.PC00.LPCB.H_EC"
#define MS02_FAN	0xd5
#define MS02_TEMP	0xdd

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

struct ms02_data {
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

static int ms02_read(struct device *dev, enum hwmon_sensor_types type,
		     u32 attr, int channel, long *val)
{
	struct ms02_data *data = dev_get_drvdata(dev);
	struct ms02_sample *sample;
	int value;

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
	.visible = 0444,
	.read = ms02_read,
	.read_string = ms02_read_string,
};

#define MS02_FAN_ATTRS	(HWMON_F_INPUT | HWMON_F_LABEL)
#define MS02_TEMP_ATTRS	(HWMON_T_INPUT | HWMON_T_LABEL)

static const struct hwmon_channel_info * const ms02_info[] = {
	HWMON_CHANNEL_INFO(fan, MS02_FAN_ATTRS, MS02_FAN_ATTRS, MS02_FAN_ATTRS),
	HWMON_CHANNEL_INFO(temp, MS02_TEMP_ATTRS, MS02_TEMP_ATTRS),
	NULL
};

static const struct hwmon_chip_info ms02_chip = {
	.ops = &ms02_ops,
	.info = ms02_info,
};

static int __init ms02_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ms02_data *data;
	struct device *hwmon;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	if (ACPI_FAILURE(acpi_get_handle(NULL, MS02_EC_PATH, &data->ec)) ||
	    !acpi_has_method(data->ec, "EC2R"))
		return dev_err_probe(dev, -ENODEV, "Missing ACPI " MS02_EC_PATH ".EC2R\n");

	mutex_init(&data->lock);
	hwmon = devm_hwmon_device_register_with_info(dev, KBUILD_MODNAME, data,
						    &ms02_chip, NULL);
	return PTR_ERR_OR_ZERO(hwmon);
}

static struct platform_driver ms02_driver = {
	.driver = { .name = KBUILD_MODNAME },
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
MODULE_VERSION("0.1.0");
