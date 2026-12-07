// SPDX-License-Identifier: GPL-2.0-only
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define KIRIN710_IP_REGULATOR_SMC	0xc500fff0
#define KIRIN710_MEDIA_SUBSYS		0
#define KIRIN710_VIVOBUS		2
#define KIRIN710_ISP_SUBSYS		6
#define KIRIN710_ISP_CLOCKDEP		20
#define MEDIA_AUTODIV_CLK_EN		0x10
#define MEDIA_AUTODIV_CLK_DIS		0x14
#define MEDIA_AUTODIV_CLK_STAT		0x18

struct kirin710_media_supply {
	struct regulator_desc desc;
	void __iomem *media_crg;
	struct clk *bus_clk;
	u32 autodiv_offset;
	u32 autodiv_gate;
	bool enabled;
};

static void kirin710_autodiv(struct kirin710_media_supply *s, bool bypass,
			   bool gated_on)
{
	void __iomem *base = s->media_crg;
	u32 val;

	if (!gated_on)
		writel(s->autodiv_gate, base + MEDIA_AUTODIV_CLK_DIS);
	val = readl(base + s->autodiv_offset);
	writel(bypass ? val | BIT(0) : val & ~BIT(0), base + s->autodiv_offset);
	if (gated_on)
		writel(s->autodiv_gate, base + MEDIA_AUTODIV_CLK_EN);
}

static int kirin710_media_switch(struct regulator_dev *rdev, bool enable)
{
	struct kirin710_media_supply *supply = rdev_get_drvdata(rdev);
	struct arm_smccc_res res;
	bool bypass = false, gated_on = false;
	int ret;

	if (enable && supply->desc.id == KIRIN710_VIVOBUS) {
		struct clk *clk = of_clk_get(rdev_get_dev(rdev)->of_node, 0);

		if (IS_ERR(clk))
			return PTR_ERR(clk);
		ret = clk_prepare_enable(clk);
		if (ret) {
			clk_put(clk);
			return ret;
		}
		supply->bus_clk = clk;
	}

	/* The regulator core holds media_subsys across these register accesses. */
	if (supply->autodiv_gate) {
		bypass = readl(supply->media_crg + supply->autodiv_offset) & BIT(0);
		gated_on = readl(supply->media_crg + MEDIA_AUTODIV_CLK_STAT) &
			   supply->autodiv_gate;
		kirin710_autodiv(supply, true, false);
	}
	ret = 0;
	if (supply->desc.id != KIRIN710_ISP_CLOCKDEP) {
		arm_smccc_smc(KIRIN710_IP_REGULATOR_SMC, supply->desc.id,
			      enable, 0, 0, 0, 0, 0, &res);
		if (res.a0)
			ret = -EIO;
	}
	if (supply->autodiv_gate && ret)
		kirin710_autodiv(supply, bypass, gated_on);
	else if (supply->autodiv_gate && enable)
		kirin710_autodiv(supply, false, true);
	if (supply->bus_clk && ((enable && ret) || (!enable && !ret))) {
		clk_disable_unprepare(supply->bus_clk);
		clk_put(supply->bus_clk);
		supply->bus_clk = NULL;
	}
	if (!ret)
		supply->enabled = enable;
	return ret;
}

static int kirin710_media_enable(struct regulator_dev *rdev)
{
	return kirin710_media_switch(rdev, true);
}

static int kirin710_media_disable(struct regulator_dev *rdev)
{
	return kirin710_media_switch(rdev, false);
}

static int kirin710_media_is_enabled(struct regulator_dev *rdev)
{
	struct kirin710_media_supply *supply = rdev_get_drvdata(rdev);

	return supply->enabled;
}

static const struct regulator_ops kirin710_media_ops = {
	.enable = kirin710_media_enable,
	.disable = kirin710_media_disable,
	.is_enabled = kirin710_media_is_enabled,
};

static void kirin710_remove_media_clocks(void *data)
{
	platform_device_unregister(data);
}

static int kirin710_media_probe(struct platform_device *pdev)
{
	static struct regulator_consumer_supply clocks =
		REGULATOR_SUPPLY("media", "kirin710-media1-clocks");
	struct device *dev = &pdev->dev;
	struct platform_device *clkdev;
	struct resource *res;
	void __iomem *base;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;
	/* MEDIA1 CRG is shared with the clock controller. */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < 0x174)
		return -EINVAL;
	base = devm_ioremap(dev, res->start, resource_size(res));
	if (!base)
		return -ENOMEM;

	for_each_available_child_of_node_scoped(dev->of_node, node) {
		struct regulator_config cfg = { .dev = dev, .of_node = node };
		struct regulator_init_data *init;
		struct kirin710_media_supply *supply;
		struct regulator_dev *rdev;
		u32 id, fake;

		if (!of_device_is_compatible(node, "ip-regulator-atf") ||
		    of_property_read_u32(node, "hisilicon,hisi-regulator-id", &id) ||
		    (id != KIRIN710_MEDIA_SUBSYS && id != KIRIN710_ISP_CLOCKDEP &&
		     id != KIRIN710_VIVOBUS && id != KIRIN710_ISP_SUBSYS))
			continue;
		if (of_property_read_u32(node, "hisilicon,hisi-regulator-is-fake", &fake) ||
		    fake != (id == KIRIN710_ISP_CLOCKDEP))
			return -EINVAL;
		supply = devm_kzalloc(dev, sizeof(*supply), GFP_KERNEL);
		if (!supply)
			return -ENOMEM;
		if (of_property_read_string(node, "regulator-name", &supply->desc.name))
			return -EINVAL;
		if (id != KIRIN710_MEDIA_SUBSYS &&
		    of_property_read_string(node, "hisilicon,supply_name", &supply->desc.supply_name))
			return -EINVAL;
		supply->media_crg = base;
		if (id == KIRIN710_VIVOBUS) {
			supply->autodiv_offset = 0x170;
			supply->autodiv_gate = BIT(1);
		} else if (id == KIRIN710_ISP_SUBSYS) {
			supply->autodiv_offset = 0x164;
			supply->autodiv_gate = BIT(4);
		}
		supply->desc.id = id;
		supply->desc.type = REGULATOR_VOLTAGE;
		supply->desc.owner = THIS_MODULE;
		supply->desc.ops = &kirin710_media_ops;
		cfg.driver_data = supply;
		init = of_get_regulator_init_data(dev, node, &supply->desc);
		if (!init)
			return -ENOMEM;
		if (id == KIRIN710_MEDIA_SUBSYS) {
			init->consumer_supplies = &clocks;
			init->num_consumer_supplies = 1;
		}
		cfg.init_data = init;
		rdev = devm_regulator_register(dev, &supply->desc, &cfg);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "registering %pOFn\n", node);
	}
	clkdev = platform_device_register_data(dev, "kirin710-media1-clocks",
					       PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(clkdev))
		return PTR_ERR(clkdev);
	return devm_add_action_or_reset(dev, kirin710_remove_media_clocks, clkdev);
}

static const struct of_device_id kirin710_media_match[] = {
	{ .compatible = "hisilicon,hisi_regulator_ip_atf_core" },
	{}
};
MODULE_DEVICE_TABLE(of, kirin710_media_match);

static struct platform_driver kirin710_media_driver = {
	.probe = kirin710_media_probe,
	.driver = {
		.name = "kirin710-media-regulator",
		.of_match_table = kirin710_media_match,
	},
};
module_platform_driver(kirin710_media_driver);

MODULE_DESCRIPTION("Kirin 710 media subsystem regulators");
MODULE_LICENSE("GPL");
