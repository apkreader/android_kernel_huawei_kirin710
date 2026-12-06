// SPDX-License-Identifier: GPL-2.0-only
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

struct hisi_vibrator {
	struct led_classdev led;
	struct regulator *supply;
	bool enabled;
};

static int hisi_vibrator_set(struct led_classdev *led, enum led_brightness level)
{
	struct hisi_vibrator *vib = container_of(led, struct hisi_vibrator, led);
	bool enable = level != LED_OFF;
	int ret;

	if (vib->enabled == enable)
		return 0;
	ret = enable ? regulator_enable(vib->supply) : regulator_disable(vib->supply);
	if (!ret)
		vib->enabled = enable;
	return ret;
}

static int hisi_vibrator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hisi_vibrator *vib;
	u32 min_uv, max_uv;
	int ret;

	vib = devm_kzalloc(dev, sizeof(*vib), GFP_KERNEL);
	if (!vib)
		return -ENOMEM;
	vib->supply = devm_regulator_get(dev, "vibrator-vdd");
	if (IS_ERR(vib->supply))
		return dev_err_probe(dev, PTR_ERR(vib->supply), "motor supply unavailable\n");
	if (of_property_read_u32(dev->of_node, "vibrator_vout_min_voltage", &min_uv) ||
	    of_property_read_u32(dev->of_node, "vibrator_vout_max_voltage", &max_uv))
		return -EINVAL;
	ret = regulator_set_voltage(vib->supply, min_uv, max_uv);
	if (ret)
		return dev_err_probe(dev, ret, "cannot set motor voltage\n");

	vib->led.name = "vibrator";
	vib->led.max_brightness = 1;
	vib->led.default_trigger = "transient";
	vib->led.flags = LED_CORE_SUSPENDRESUME;
	vib->led.brightness_set_blocking = hisi_vibrator_set;
	return devm_led_classdev_register(dev, &vib->led);
}

static const struct of_device_id hisi_vibrator_ids[] = {
	{ .compatible = "hisilicon,vibrator" },
	{}
};
MODULE_DEVICE_TABLE(of, hisi_vibrator_ids);

static struct platform_driver hisi_vibrator_driver = {
	.probe = hisi_vibrator_probe,
	.driver = {
		.name = "hisi-vibrator",
		.of_match_table = hisi_vibrator_ids,
	},
};
module_platform_driver(hisi_vibrator_driver);

MODULE_DESCRIPTION("HiSilicon regulator-powered vibrator");
MODULE_LICENSE("GPL");
