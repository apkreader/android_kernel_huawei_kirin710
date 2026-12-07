// SPDX-License-Identifier: GPL-2.0-only
/* Board power sequencing for sensors on the HISP120 internal I2C bus. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

enum step_type { SUPPLY, GPIO, MCLK };

static const struct sensor_control {
	const char *step, *name;
	enum step_type type;
} controls[] = {
	{ "sensor_vcm_avdd", "vcm", SUPPLY },
	{ "sensor_avdd", "avdd", SUPPLY },
	{ "sensor_avdd2", "avdd2", SUPPLY },
	{ "sensor_dvdd", "dvdd", SUPPLY },
	{ "sensor_iovdd", "iovdd", SUPPLY },
	{ "sensor_bvdd", "bvdd", SUPPLY },
	{ "sensor_rst", "reset", GPIO },
	{ "sensor_rst2", "reset2", GPIO },
	{ "sensor_suspend", "suspend", GPIO },
	{ "sensor_suspend2", "suspend2", GPIO },
	{ "sensor_pwdn", "pwdn", GPIO },
	{ "sensor_mipi_sw", "mipisw", GPIO },
	{ "sensor_mclk", NULL, MCLK },
};

struct sensor_step {
	unsigned int control, value, delay_ms;
};

struct sensor_sequence {
	struct sensor_step steps[16];
	unsigned int count;
};

struct mar_sensor {
	struct device *dev;
	struct clk *clk;
	struct regulator *supply[ARRAY_SIZE(controls)];
	int gpio_index[ARRAY_SIZE(controls)];
	unsigned long active;
	u32 frequency;
	struct sensor_sequence up, down;
};

/* Candidate modules share reset, power-down and MIPI switch lines. */
static DEFINE_MUTEX(sensor_lock);
static struct mar_sensor *owner;

static int parse_sequence(struct mar_sensor *sensor, const char *prefix,
			  struct sensor_sequence *seq)
{
	struct device *dev = sensor->dev;
	char names[64], values[64], delays[64];
	int count, i;

	snprintf(names, sizeof(names), "%s-type", prefix);
	snprintf(values, sizeof(values), "%s-cfg-val", prefix);
	snprintf(delays, sizeof(delays), "%s-delay", prefix);
	count = of_property_count_strings(dev->of_node, names);
	if (count <= 0 || count > ARRAY_SIZE(seq->steps) ||
	    of_property_count_u32_elems(dev->of_node, values) != count ||
	    of_property_count_u32_elems(dev->of_node, delays) != count)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		struct sensor_step *step = &seq->steps[i];
		const char *name;
		unsigned int j;
		int ret;

		ret = of_property_read_string_index(dev->of_node, names, i, &name);
		if (ret)
			return ret;
		for (j = 0; j < ARRAY_SIZE(controls); j++)
			if (!strcmp(name, controls[j].step))
				break;
		if (j == ARRAY_SIZE(controls))
			return -EINVAL;
		step->control = j;
		if (of_property_read_u32_index(dev->of_node, values, i, &step->value) ||
		    of_property_read_u32_index(dev->of_node, delays, i, &step->delay_ms))
			return -EINVAL;
		if (controls[j].type == GPIO) {
			ret = of_property_match_string(dev->of_node, "huawei,gpio-ctrl-types",
						       controls[j].name);
			if (ret < 0 || step->value > 1)
				return -EINVAL;
			sensor->gpio_index[j] = ret;
		} else if (controls[j].type == SUPPLY && !sensor->supply[j]) {
			sensor->supply[j] = devm_regulator_get_optional(dev, controls[j].name);
			if (IS_ERR(sensor->supply[j]))
				return PTR_ERR(sensor->supply[j]);
		}
	}
	seq->count = count;
	return 0;
}

static int apply_step(struct mar_sensor *s, const struct sensor_step *step, bool on)
{
	unsigned int i = step->control;
	struct regulator *supply = s->supply[i];
	struct gpio_desc *gpio;
	int ret = 0;

	if (!on && !test_bit(i, &s->active))
		return 0;
	switch (controls[i].type) {
	case SUPPLY:
		if (on) {
			ret = regulator_set_voltage(supply, step->value, step->value);
			if (!ret)
				ret = regulator_enable(supply);
			if (ret)
				regulator_set_voltage(supply, 0, INT_MAX);
		} else {
			ret = regulator_disable(supply);
			if (!ret)
				regulator_set_voltage(supply, 0, INT_MAX);
		}
		break;
	case GPIO:
		gpio = gpiod_get_index(s->dev, NULL, s->gpio_index[i], GPIOD_ASIS);
		if (IS_ERR(gpio))
			return PTR_ERR(gpio);
		ret = gpiod_direction_output_raw(gpio, step->value);
		gpiod_put(gpio);
		break;
	case MCLK:
		if (on) {
			ret = clk_set_rate(s->clk, s->frequency);
			if (!ret && clk_get_rate(s->clk) != s->frequency)
				ret = -ERANGE;
			if (!ret)
				ret = clk_prepare_enable(s->clk);
		} else {
			clk_disable_unprepare(s->clk);
		}
		break;
	}
	if (ret)
		return ret;
	if (on)
		set_bit(i, &s->active);
	else if (controls[i].type != GPIO)
		clear_bit(i, &s->active);
	if (step->delay_ms)
		fsleep(step->delay_ms * 1000);
	return 0;
}

static int power_down(struct mar_sensor *s)
{
	int i, err = 0;

	for (i = 0; i < s->down.count; i++) {
		int ret = apply_step(s, &s->down.steps[i], false);

		if (ret && !err)
			err = ret;
	}
	if (!err) {
		s->active = 0;
		owner = NULL;
	}
	return err;
}

static int mar_sensor_resume(struct device *dev)
{
	struct mar_sensor *s = dev_get_drvdata(dev);
	int ret = 0, i;

	mutex_lock(&sensor_lock);
	if (owner && owner != s) {
		ret = -EBUSY;
		goto out;
	}
	if (owner && (ret = power_down(s)))
		goto out;
	owner = s;
	for (i = 0; i < s->up.count; i++) {
		ret = apply_step(s, &s->up.steps[i], true);
		if (ret) {
			dev_err(dev, "%s failed: %d\n", controls[s->up.steps[i].control].step, ret);
			if (power_down(s))
				dev_err(dev, "sensor power rollback incomplete\n");
			break;
		}
	}
out:
	mutex_unlock(&sensor_lock);
	return ret;
}

static int mar_sensor_suspend(struct device *dev)
{
	struct mar_sensor *s = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&sensor_lock);
	if (owner == s)
		ret = power_down(s);
	mutex_unlock(&sensor_lock);
	return ret;
}

static int mar_sensor_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mar_sensor *s;
	int ret;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	s->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(s->clk))
		return dev_err_probe(dev, PTR_ERR(s->clk), "getting sensor clock\n");
	ret = of_property_read_u32(dev->of_node, "huawei,mclk", &s->frequency);
	if (!ret)
		ret = parse_sequence(s, "huawei,cam-power-seq", &s->up);
	if (!ret)
		ret = parse_sequence(s, "huawei,cam-power-down-seq", &s->down);
	if (ret)
		return dev_err_probe(dev, ret, "reading sensor power sequence\n");
	platform_set_drvdata(pdev, s);
	pm_runtime_enable(dev);
	return 0;
}

static void mar_sensor_remove(struct platform_device *pdev)
{
	pm_runtime_disable(&pdev->dev);
	mar_sensor_suspend(&pdev->dev);
}

static const struct dev_pm_ops sensor_pm = {
	RUNTIME_PM_OPS(mar_sensor_suspend, mar_sensor_resume, NULL)
};
static const struct of_device_id sensor_ids[] = {
	{ .compatible = "huawei,sensor" }, {}
};
static struct platform_driver mar_sensor_driver = {
	.probe = mar_sensor_probe,
	.remove = mar_sensor_remove,
	.driver = {
		.name = "kirin710-camera-sensor",
		.of_match_table = sensor_ids,
		.pm = &sensor_pm,
	},
};
module_platform_driver(mar_sensor_driver);
MODULE_DEVICE_TABLE(of, sensor_ids);
MODULE_LICENSE("GPL");
