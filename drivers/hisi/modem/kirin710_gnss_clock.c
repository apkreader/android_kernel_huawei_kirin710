// SPDX-License-Identifier: GPL-2.0
/* Reference clock requested by the Balong modem for Hi1102 GNSS acquisition. */
#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <huawei_platform/connectivity/huawei_gps.h>

static struct clk_bulk_data gps_clocks[] = {
	{ .id = "ref_clk" }, { .id = "mux_clk" },
	{ .id = "mdm_clk0" }, { .id = "mdm_clk1" }, { .id = "mdm_clk2" },
};
static bool enabled;

/* The modem serializes callbacks with registration and unregistration. */
static int select_reference(bool enable, gps_modem_id_enum modem, gps_rat_mode_enum rat)
{
	struct clk *ref = gps_clocks[0].clk;
	struct clk *parent;
	int ret;

	if (!enable) {
		if (enabled)
			clk_disable_unprepare(ref);
		enabled = false;
		return 0;
	}

	/* With no registered network, the modem reports an unknown RAT. */
	if (rat == gps_rat_mode_cdma)
		parent = gps_clocks[3].clk;
	else if (modem == gps_modem_id_0)
		parent = gps_clocks[2].clk;
	else
		parent = gps_clocks[4].clk;
	ret = clk_set_parent(gps_clocks[1].clk, parent);
	if (ret || enabled)
		return ret;
	ret = clk_prepare_enable(ref);
	if (!ret)
		enabled = true;
	return ret;
}

static int kirin710_gnss_probe(struct platform_device *pdev)
{
	int ret;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;
	ret = devm_clk_bulk_get(&pdev->dev, ARRAY_SIZE(gps_clocks), gps_clocks);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "GPS reference clocks unavailable\n");
	register_gps_set_ref_clk_func(select_reference);
	return 0;
}

static void kirin710_gnss_remove(struct platform_device *pdev)
{
	register_gps_set_ref_clk_func(NULL);
	select_reference(false, gps_modem_id_0, gps_rat_mode_gsm);
}

static const struct of_device_id kirin710_gnss_match[] = {
	{ .compatible = "hisilicon,hisi_gps" }, {}
};
MODULE_DEVICE_TABLE(of, kirin710_gnss_match);

static struct platform_driver kirin710_gnss_clock_driver = {
	.probe = kirin710_gnss_probe,
	.remove = kirin710_gnss_remove,
	.driver = {
		.name = "kirin710-gnss-clock",
		.of_match_table = kirin710_gnss_match,
	},
};
module_platform_driver(kirin710_gnss_clock_driver);
MODULE_LICENSE("GPL");
