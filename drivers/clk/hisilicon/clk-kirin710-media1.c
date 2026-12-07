// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

struct media1_gate {
	struct clk_hw hw;
	void __iomem *reg;
	struct clk *companion;
	u32 mask;
	bool hiword;
	bool acquired;
};

static bool media1_gate_on(struct media1_gate *g)
{
	return readl(g->reg + (g->hiword ? 0 : 8)) & g->mask;
}

static void media1_gate_switch(struct media1_gate *g, bool on)
{
	if (g->hiword)
		writel((g->mask << 16) | (on ? g->mask : 0), g->reg);
	else
		writel(g->mask, g->reg + (on ? 0 : 4));
}

static int media1_gate_prepare(struct clk_hw *hw)
{
	struct media1_gate *g = container_of(hw, struct media1_gate, hw);

	return clk_prepare(g->companion);
}

static void media1_gate_unprepare(struct clk_hw *hw)
{
	struct media1_gate *g = container_of(hw, struct media1_gate, hw);

	clk_unprepare(g->companion);
}

static int media1_gate_enable(struct clk_hw *hw)
{
	struct media1_gate *g = container_of(hw, struct media1_gate, hw);
	int ret;

	/* Firmware can leave a gate enabled for the running display. */
	g->acquired = !media1_gate_on(g);
	if (g->acquired)
		media1_gate_switch(g, true);
	ret = clk_enable(g->companion);
	if (ret && g->acquired)
		media1_gate_switch(g, false);
	return ret;
}

static void media1_gate_disable(struct clk_hw *hw)
{
	struct media1_gate *g = container_of(hw, struct media1_gate, hw);

	if (g->acquired)
		media1_gate_switch(g, false);
	clk_disable(g->companion);
}

static int media1_gate_is_enabled(struct clk_hw *hw)
{
	return media1_gate_on(container_of(hw, struct media1_gate, hw));
}

static const struct clk_ops media1_gate_ops = {
	.prepare = media1_gate_prepare,
	.unprepare = media1_gate_unprepare,
	.enable = media1_gate_enable,
	.disable = media1_gate_disable,
	.is_enabled = media1_gate_is_enabled,
};

static struct clk_hw *media1_register_gate(struct device *dev, const char *name,
		const char *parent, void __iomem *reg, u32 mask, bool hiword,
		struct clk *companion)
{
	struct clk_init_data init = {
		.name = name, .ops = &media1_gate_ops, .flags = CLK_IGNORE_UNUSED | CLK_SET_RATE_PARENT,
		.parent_names = &parent, .num_parents = 1,
	};
	struct media1_gate *g;
	int ret;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return ERR_PTR(-ENOMEM);
	g->hw.init = &init;
	g->reg = reg;
	g->mask = mask;
	g->hiword = hiword;
	g->companion = companion;
	ret = devm_clk_hw_register(dev, &g->hw);
	return ret ? ERR_PTR(ret) : &g->hw;
}

static void media1_remove_provider(void *data)
{
	of_clk_del_provider(data);
	of_node_put(data);
}

static int media1_publish(struct device *dev, struct device_node *crg, struct clk_hw *hw)
{
	struct device_node *node;
	int ret;

	if (IS_ERR(hw))
		return PTR_ERR(hw);
	node = of_get_child_by_name(crg, clk_hw_get_name(hw));
	if (!node)
		return -ENOENT;
	ret = of_clk_add_hw_provider(node, of_clk_hw_simple_get, hw);
	if (ret) {
		of_node_put(node);
		return ret;
	}
	return devm_add_action_or_reset(dev, media1_remove_provider, node);
}

static int media1_register_pll_mux(struct device *dev, struct device_node *crg,
				   const char *name, void __iomem *reg, u8 shift,
				   bool read_only)
{
	static const struct clk_parent_data parents[] = {
		{ .name = "clk_ppll4_media" }, { .name = "clk_ppll0_media" },
		{ .name = "clk_ppll2_media" }, { .name = "clk_ppll3_media" },
	};
	static const u32 selections[] = { 1, 2, 4, 8 };
	struct clk_hw *hw;

	hw = devm_clk_hw_register_mux_parent_data_table(dev, name, parents, ARRAY_SIZE(parents),
		read_only ? 0 : CLK_SET_RATE_PARENT, reg, shift, 4,
		read_only ? CLK_MUX_READ_ONLY : CLK_MUX_HIWORD_MASK, selections, NULL);
	return media1_publish(dev, crg, hw);
}

static int media1_register_vivobus(struct device *dev, struct device_node *crg,
				   void __iomem *base)
{
	struct clk *ddr;
	struct clk_hw *hw;
	int ret;

	/* Firmware manages the shared bus rate. */
	ret = media1_register_pll_mux(dev, crg, "clk_vivobus_mux", base + 0x74, 6, true);
	if (ret)
		return ret;
	hw = media1_register_gate(dev, "clk_vivobus_gt", "clk_vivobus_mux",
				  base + 0x84, BIT(3), true, NULL);
	ret = media1_publish(dev, crg, hw);
	if (ret)
		return ret;
	hw = devm_clk_hw_register_divider(dev, "clk_vivobus_div", "clk_vivobus_gt",
					  0, base + 0x74, 0, 6, CLK_DIVIDER_READ_ONLY, NULL);
	ret = media1_publish(dev, crg, hw);
	if (ret)
		return ret;
	hw = media1_register_gate(dev, "clk_vivobus2ddr", "clk_vivobus_div",
				  base, BIT(6), false, NULL);
	ret = media1_publish(dev, crg, hw);
	if (ret)
		return ret;
	ddr = devm_clk_hw_get_clk(dev, hw, "vivobus-ddr");
	if (IS_ERR(ddr))
		return PTR_ERR(ddr);
	hw = media1_register_gate(dev, "clk_vivobusdvfs", "clk_vivobus_div",
				  base, BIT(18), false, ddr);
	return media1_publish(dev, crg, hw);
}

struct media1_branch {
	const char *mux, *gate, *div, *output;
	u32 mux_offset, mux_shift, gate_bit, div_offset, output_bit;
	bool firmware_rate;
};

static int media1_register_pipeline_clocks(struct device *dev, struct device_node *crg,
				      void __iomem *base)
{
	static const struct media1_branch branches[] = {
		{ "sel_edc0_pll", "clk_edc0_gt", "clk_edc0_div", "clk_edc0",
		  0x68, 6, 7, 0x68, 15, true },
		{ "clkmux_ldi0", "clkgt_ldi0", "clkdiv_ldi0", "clk_ldi0",
		  0x60, 6, 9, 0x60, 16, true },
		{ "sel_ispcpu", "clk_ispcpu_gt", "clk_ispcpu_div", "clk_ispcpufreq",
		  0x60, 10, 5, 0x70, 12 },
		{ "clkmux_ispfunc", "clkgt_ispfunc", "clkdiv_ispfunc", "clk_ispfuncfreq",
		  0x6c, 6, 6, 0x6c, 13 },
	};
	static const char * const i2c_parents[] = { "clk_media_tcxo", "clk_isp_i2c_media" };
	struct clk_hw *hw;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(branches); i++) {
		const struct media1_branch *b = &branches[i];

		ret = media1_register_pll_mux(dev, crg, b->mux, base + b->mux_offset,
					      b->mux_shift, b->firmware_rate);
		if (ret)
			return ret;
		hw = media1_register_gate(dev, b->gate, b->mux, base + 0x84,
					  BIT(b->gate_bit), true, NULL);
		ret = media1_publish(dev, crg, hw);
		if (ret)
			return ret;
		hw = devm_clk_hw_register_divider(dev, b->div, b->gate,
			b->firmware_rate ? 0 : CLK_SET_RATE_PARENT, base + b->div_offset,
			0, 6, b->firmware_rate ? CLK_DIVIDER_READ_ONLY : CLK_DIVIDER_HIWORD_MASK, NULL);
		ret = media1_publish(dev, crg, hw);
		if (ret)
			return ret;
		hw = media1_register_gate(dev, b->output, b->div, base, BIT(b->output_bit),
					  false, NULL);
		ret = media1_publish(dev, crg, hw);
		if (ret)
			return ret;
	}
	hw = devm_clk_hw_register_mux(dev, "clk_ispi2c_mux", i2c_parents, ARRAY_SIZE(i2c_parents),
		CLK_SET_RATE_PARENT, base + 0x78, 2, 1, CLK_MUX_HIWORD_MASK, NULL);
	ret = media1_publish(dev, crg, hw);
	if (ret)
		return ret;
	hw = media1_register_gate(dev, "clk_ispi2c", "clk_ispi2c_mux", base, BIT(9), false, NULL);
	return media1_publish(dev, crg, hw);
}

struct media1_power {
	struct regulator *supply;
	bool handoff;
};

static int media1_resume(struct device *dev)
{
	struct media1_power *power = dev_get_drvdata(dev);

	return regulator_enable(power->supply);
}

static int media1_suspend(struct device *dev)
{
	struct media1_power *power = dev_get_drvdata(dev);

	return regulator_disable(power->supply);
}

static const struct dev_pm_ops media1_pm_ops = {
	RUNTIME_PM_OPS(media1_suspend, media1_resume, NULL)
};

static void media1_sync_state(struct device *dev)
{
	struct media1_power *power = dev_get_drvdata(dev);

	if (power->handoff) {
		power->handoff = false;
		pm_runtime_put_sync(dev);
	}
}

static void media1_release_handoff(void *dev)
{
	media1_sync_state(dev);
}

static int media1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *crg __free(device_node) =
		of_find_compatible_node(NULL, NULL, "hisilicon,media1-crg");
	struct media1_power *power;
	struct resource res;
	void __iomem *base;
	int ret;

	if (!crg || of_address_to_resource(crg, 0, &res) || resource_size(&res) < 0x88)
		return -EINVAL;
	base = devm_ioremap(dev, res.start, resource_size(&res));
	if (!base)
		return -ENOMEM;
	power = devm_kzalloc(dev, sizeof(*power), GFP_KERNEL);
	if (!power)
		return -ENOMEM;
	power->supply = devm_regulator_get(dev, "media");
	if (IS_ERR(power->supply))
		return dev_err_probe(dev, PTR_ERR(power->supply), "getting media power supply\n");
	platform_set_drvdata(pdev, power);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;
	/* Keep firmware scanout powered until the display has taken its own vote. */
	power->handoff = true;
	ret = devm_add_action_or_reset(dev, media1_release_handoff, dev);
	if (ret)
		return ret;
	ret = media1_register_vivobus(dev, crg, base);
	if (ret)
		return ret;
	return media1_register_pipeline_clocks(dev, crg, base);
}

static struct platform_driver media1_driver = {
	.probe = media1_probe,
	.driver = {
		.name = "kirin710-media1-clocks",
		.pm = &media1_pm_ops,
		.sync_state = media1_sync_state,
	},
};
module_platform_driver(media1_driver);

MODULE_ALIAS("platform:kirin710-media1-clocks");
MODULE_DESCRIPTION("Kirin 710 MEDIA1 clock controller");
MODULE_LICENSE("GPL");
