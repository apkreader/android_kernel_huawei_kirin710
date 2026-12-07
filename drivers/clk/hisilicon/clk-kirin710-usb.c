// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/fwnode.h>
#include <linux/hwspinlock.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox/kirin710.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define KIRIN710_VOLT_LOCK	19
#define KIRIN710_LOW_TEMP	GENMASK(27, 26)
#define KIRIN710_VOLT_CURRENT	GENMASK(29, 28)
#define KIRIN710_VOLT_AVS_OFF	GENMASK(31, 30)
#define KIRIN710_FAST_AVS_CMD	0x000d0002
#define KIRIN710_FAST_AVS_ID	13

struct kirin710_dvfs {
	struct device *dev;
	struct hwspinlock *lock;
	struct mbox_client client;
	struct mbox_chan *channel;
	void __iomem *base;
	resource_size_t size;
};

struct kirin710_dvfs_clk {
	struct clk_hw hw;
	struct kirin710_dvfs *dvfs;
	void __iomem *request;
	void __iomem *status;
	u32 mask;
	u32 volt[2];
	unsigned long threshold_hz;
	unsigned long low_temp_hz;
};

static int kirin710_dvfs_vote(struct kirin710_dvfs_clk *clk, u32 level)
{
	unsigned long flags;
	u32 request;
	int ret;

	ret = hwspin_lock_timeout_irqsave(clk->dvfs->lock, 10, &flags);
	if (ret)
		return ret;

	request = readl(clk->request);
	request &= ~clk->mask;
	request |= level << __ffs(clk->mask);
	writel(request, clk->request);
	hwspin_unlock_irqrestore(clk->dvfs->lock, &flags);
	return 0;
}

static void kirin710_dvfs_unprepare(struct clk_hw *hw)
{
	struct kirin710_dvfs_clk *clk = container_of(hw, struct kirin710_dvfs_clk, hw);

	if (kirin710_dvfs_vote(clk, 0))
		dev_warn(clk->dvfs->dev, "could not clear %s voltage vote\n",
			 clk_hw_get_name(hw));
}

static bool kirin710_dvfs_can_run(struct kirin710_dvfs_clk *clk, unsigned long rate)
{
	return rate <= clk->low_temp_hz || !(readl(clk->status) & KIRIN710_LOW_TEMP);
}

static int kirin710_dvfs_prepare(struct clk_hw *hw)
{
	struct kirin710_dvfs_clk *clk = container_of(hw, struct kirin710_dvfs_clk, hw);
	u32 message[8] = { KIRIN710_FAST_AVS_CMD, KIRIN710_FAST_AVS_ID };
	unsigned long rate = 0;
	u32 status, level = clk->volt[1];
	int ret;

	if (clk->threshold_hz) {
		rate = clk_hw_get_rate(hw);
		if (!rate || !kirin710_dvfs_can_run(clk, rate))
			return -ERANGE;
		level = clk->volt[rate > clk->threshold_hz];
	}

	ret = kirin710_dvfs_vote(clk, level);
	if (ret)
		return ret;

	status = readl(clk->status);
	if (!(status & KIRIN710_VOLT_AVS_OFF) &&
	    FIELD_GET(KIRIN710_VOLT_CURRENT, status) < level) {
		ret = mbox_send_message(clk->dvfs->channel, message);
		if (ret < 0)
			goto clear_vote;
	}

	ret = readl_poll_timeout(clk->status, status,
				 FIELD_GET(KIRIN710_VOLT_CURRENT, status) >= level,
				 150, 120000);
	if (!ret && clk->threshold_hz && !kirin710_dvfs_can_run(clk, rate))
		ret = -ERANGE;
	if (!ret)
		return 0;

clear_vote:
	kirin710_dvfs_unprepare(hw);
	return ret;
}

static int kirin710_secs_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	struct kirin710_dvfs_clk *clk = container_of(hw, struct kirin710_dvfs_clk, hw);
	int ret;

	if (!kirin710_dvfs_can_run(clk, req->rate))
		return -ERANGE;

	ret = clk_hw_determine_rate_no_reparent(hw, req);
	if (ret)
		return ret;

	return kirin710_dvfs_can_run(clk, req->rate) ? 0 : -ERANGE;
}

static const struct clk_ops kirin710_usb_ops = {
	.prepare = kirin710_dvfs_prepare,
	.unprepare = kirin710_dvfs_unprepare,
};

static const struct clk_ops kirin710_secs_ops = {
	.prepare = kirin710_dvfs_prepare,
	.unprepare = kirin710_dvfs_unprepare,
	.determine_rate = kirin710_secs_determine_rate,
};

static void kirin710_dvfs_free_channel(void *channel)
{
	mbox_free_channel(channel);
}

static void kirin710_dvfs_remove_provider(void *node)
{
	of_clk_del_provider(node);
	of_node_put(node);
}

enum kirin710_vote_mode {
	KIRIN710_FIXED_RATE,
	KIRIN710_PARENT_RATE,
	KIRIN710_THERMAL_RATE,
};

static int kirin710_dvfs_register(struct kirin710_dvfs *dvfs, const char *vote_name,
				 const char *clock_name, u32 request_mask,
				 enum kirin710_vote_mode mode)
{
	struct device *dev = dvfs->dev;
	struct device_node *vote, *clock;
	struct clk_init_data init = {};
	struct kirin710_dvfs_clk *clk;
	const char *parent;
	u32 request[2], status, id, clock_id, levels, freq, cap = 0, volt[2];
	int ret;

	vote = of_get_child_by_name(dev->of_node, vote_name);
	if (!vote)
		return -ENOENT;

	ret = of_property_read_u32_array(vote, "perivolt-poll-reg", request, 2) ||
	      of_property_read_u32(vote, "perivolt-poll-lpmcu", &status) ||
	      of_property_read_u32(vote, "perivolt-poll-id", &id);
	of_node_put(vote);
	if (ret || request[1] != request_mask || (request[0] & 3) || (status & 3) ||
	    (u64)max(request[0], status) + sizeof(u32) > dvfs->size)
		return -EINVAL;

	clock = of_find_node_by_name(NULL, clock_name);
	if (!clock)
		return -ENOENT;

	ret = -EINVAL;
	if (!of_device_is_compatible(clock, "hisilicon,clkdev-dvfs") ||
	    of_property_read_u32(clock, "hisilicon,clk-devfreq-id", &clock_id) ||
	    id != clock_id ||
	    of_property_read_u32(clock, "hisilicon,clk-dvfs-level", &levels) ||
	    levels != 1 ||
	    of_property_read_u32(clock, "hisilicon,sensitive-freq", &freq) ||
	    of_property_read_u32_array(clock, "hisilicon,sensitive-volt", volt, 2) ||
	    volt[1] > 3 ||
	    of_property_read_string(clock, "clock-output-names", &init.name) ||
	    of_property_read_string(clock, "clock-friend-names", &parent))
		goto put_clock;

	if (mode == KIRIN710_THERMAL_RATE) {
		if (!freq || volt[0] > volt[1] ||
		    !of_property_read_bool(clock, "low_temperature_property") ||
		    of_property_read_u32(clock, "hisilicon,low-temperature-freq", &cap) ||
		    !cap || freq > ULONG_MAX / 1000 || cap > ULONG_MAX / 1000)
			goto put_clock;
		init.ops = &kirin710_secs_ops;
		/* Keep the clock rate stable until its voltage vote is released. */
		init.flags = CLK_SET_RATE_PARENT | CLK_SET_RATE_GATE;
	} else {
		if (freq)
			goto put_clock;
		init.ops = &kirin710_usb_ops;
		if (mode == KIRIN710_PARENT_RATE)
			init.flags = CLK_SET_RATE_PARENT;
	}

	ret = -ENOMEM;
	clk = devm_kzalloc(dev, sizeof(*clk), GFP_KERNEL);
	if (!clk)
		goto put_clock;

	clk->dvfs = dvfs;
	clk->request = dvfs->base + request[0];
	clk->status = dvfs->base + status;
	clk->mask = request[1];
	clk->volt[0] = volt[0];
	clk->volt[1] = volt[1];
	clk->threshold_hz = (unsigned long)freq * 1000;
	clk->low_temp_hz = (unsigned long)cap * 1000;

	init.parent_names = &parent;
	init.num_parents = 1;
	clk->hw.init = &init;
	ret = devm_clk_hw_register(dev, &clk->hw);
	if (ret)
		goto put_clock;

	/* The stock secure-power device has a name lookup and no clocks property. */
	if (mode == KIRIN710_THERMAL_RATE) {
		ret = devm_clk_hw_register_clkdev(dev, &clk->hw, init.name, NULL);
		if (ret)
			goto put_clock;
	}

	ret = of_clk_add_hw_provider(clock, of_clk_hw_simple_get, &clk->hw);
	if (!ret) {
		ret = devm_add_action_or_reset(dev, kirin710_dvfs_remove_provider, clock);
		if (ret)
			return ret;

		/*
		 * The DVFS device supplies clocks represented by a separate DT
		 * node. Unblock consumers that waited for that node to probe.
		 */
		fw_devlink_purge_absent_suppliers(of_fwnode_handle(clock));
		return 0;
	}

put_clock:
	of_node_put(clock);
	return ret;
}


static struct kirin710_dvfs *marie_saved_dvfs;

struct kirin710_g3d_clk {
	struct clk_hw hw;
	struct kirin710_dvfs *dvfs;
	u32 set_cmd[2];
	unsigned long rate;
};

static unsigned long kirin710_g3d_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct kirin710_g3d_clk *g = container_of(hw, struct kirin710_g3d_clk, hw);

	return g->rate ? g->rate : 413000000UL;
}

static long kirin710_g3d_round_rate(struct clk_hw *hw, unsigned long rate, unsigned long *parent_rate)
{
	return clamp(rate, 413000000UL, 999000000UL);
}

static DEFINE_MUTEX(kirin710_xfreq_lock);
static DEFINE_MUTEX(kirin710_ip_reg_lock);
static struct mbox_client marie_ip_reg_client;
static struct mbox_chan *marie_ip_reg_chan;

static struct mbox_chan *kirin710_get_ip_reg_chan_locked(void)
{
	if (marie_ip_reg_chan)
		return marie_ip_reg_chan;
	if (!marie_saved_dvfs || !marie_saved_dvfs->dev)
		return ERR_PTR(-EPROBE_DEFER);
	marie_ip_reg_client.dev = marie_saved_dvfs->dev;
	marie_ip_reg_client.tx_block = true;
	marie_ip_reg_client.tx_tout = 300;
	marie_ip_reg_chan = kirin710_mbox_request_channel(&marie_ip_reg_client, 14);
	if (IS_ERR(marie_ip_reg_chan)) {
		struct mbox_chan *err = marie_ip_reg_chan;
		marie_ip_reg_chan = NULL;
		return err;
	}
	devm_add_action_or_reset(marie_saved_dvfs->dev, kirin710_dvfs_free_channel, marie_ip_reg_chan);
	return marie_ip_reg_chan;
}

static int kirin710_g3d_set_rate(struct clk_hw *hw, unsigned long rate, unsigned long parent_rate)
{
	struct kirin710_g3d_clk *g = container_of(hw, struct kirin710_g3d_clk, hw);
	u32 msg[8] = { g->set_cmd[0], (u32)(rate / 1000000UL) };
	int ret;

	mutex_lock(&kirin710_xfreq_lock);
	ret = mbox_send_message(g->dvfs->channel, msg);
	mutex_unlock(&kirin710_xfreq_lock);
	if (ret < 0)
		return ret;
	g->rate = rate;
	return 0;
}

static const struct clk_ops kirin710_g3d_clk_ops = {
	.recalc_rate = kirin710_g3d_recalc_rate,
	.round_rate = kirin710_g3d_round_rate,
	.set_rate = kirin710_g3d_set_rate,
};

struct kirin710_g3d_reg {
	struct device *dev;
	struct mbox_client client;
	struct mbox_chan *chan;
	u32 enable_cmd[2];
	u32 disable_cmd[2];
	bool enabled;
	int cur_uv;
};

static int kirin710_g3d_reg_enable(struct regulator_dev *rdev)
{
	struct kirin710_g3d_reg *reg = rdev_get_drvdata(rdev);
	u32 msg[8] = { reg->enable_cmd[0], reg->enable_cmd[1] };
	int ret;

	mutex_lock(&kirin710_ip_reg_lock);
	ret = mbox_send_message(reg->chan, msg);
	mutex_unlock(&kirin710_ip_reg_lock);
	if (ret < 0)
		return ret;
	msleep(10);
	reg->enabled = true;
	return 0;
}

static int kirin710_g3d_reg_disable(struct regulator_dev *rdev)
{
	struct kirin710_g3d_reg *reg = rdev_get_drvdata(rdev);
	u32 msg[8] = { reg->disable_cmd[0], reg->disable_cmd[1] };
	int ret;

	mutex_lock(&kirin710_ip_reg_lock);
	ret = mbox_send_message(reg->chan, msg);
	mutex_unlock(&kirin710_ip_reg_lock);
	if (ret < 0)
		return ret;
	reg->enabled = false;
	return 0;
}

static int kirin710_g3d_reg_is_enabled(struct regulator_dev *rdev)
{
	struct kirin710_g3d_reg *reg = rdev_get_drvdata(rdev);

	return reg->enabled ? 1 : 0;
}

static int kirin710_g3d_reg_set_voltage(struct regulator_dev *rdev, int min_uV, int max_uV, unsigned int *sel)
{
	struct kirin710_g3d_reg *reg = rdev_get_drvdata(rdev);

	reg->cur_uv = min_uV;
	return 0;
}

static int kirin710_g3d_reg_get_voltage(struct regulator_dev *rdev)
{
	struct kirin710_g3d_reg *reg = rdev_get_drvdata(rdev);

	return reg->cur_uv ? reg->cur_uv : 800000;
}

static const struct regulator_ops kirin710_g3d_reg_ops = {
	.enable = kirin710_g3d_reg_enable,
	.disable = kirin710_g3d_reg_disable,
	.is_enabled = kirin710_g3d_reg_is_enabled,
	.set_voltage = kirin710_g3d_reg_set_voltage,
	.get_voltage = kirin710_g3d_reg_get_voltage,
};

void marie_register_gpu_power_deferred(void)
{
	struct kirin710_dvfs *dvfs = marie_saved_dvfs;
	struct device *dev;
	struct device_node *np;
	int ret;

	if (!dvfs)
		return;
	dev = dvfs->dev;

	np = of_find_node_by_name(NULL, "clk_g3d");
	if (np) {
		struct kirin710_g3d_clk *g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
		struct clk_init_data init = {
			.name = "clk_g3d",
			.ops = &kirin710_g3d_clk_ops,
		};

		if (g && !of_property_read_u32_array(np, "hisilicon,set-rate-ipc-cmd", g->set_cmd, 2)) {
			g->dvfs = dvfs;
			g->rate = 413000000UL;
			g->hw.init = &init;
			ret = devm_clk_hw_register(dev, &g->hw);
			if (!ret)
				ret = of_clk_add_hw_provider(np, of_clk_hw_simple_get, &g->hw);
			if (!ret) {
				devm_add_action_or_reset(dev, kirin710_dvfs_remove_provider, np);
				fw_devlink_purge_absent_suppliers(of_fwnode_handle(np));
				pr_info("MARIE_GPU: registered clk_g3d (cmd=0x%x)\n", g->set_cmd[0]);
			} else {
				of_node_put(np);
			}
		} else {
			of_node_put(np);
		}
	}

	for_each_compatible_node(np, NULL, "ip-regulator-lpm") {
		const char *rname = NULL;
		struct kirin710_g3d_reg *reg;
		struct regulator_desc *desc;
		struct regulator_config cfg = { .dev = dev };
		struct regulator_dev *rdev;

		if (of_property_read_string(np, "regulator-name", &rname) || strcmp(rname, "g3d"))
			continue;

		reg = devm_kzalloc(dev, sizeof(*reg), GFP_KERNEL);
		desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
		if (!reg || !desc) {
			of_node_put(np);
			break;
		}
		if (of_property_read_u32_array(np, "ip_to_lpm_enable_step", reg->enable_cmd, 2) ||
		    of_property_read_u32_array(np, "ip_to_lpm_disable_step", reg->disable_cmd, 2)) {
			of_node_put(np);
			break;
		}
		reg->dev = dev;
		reg->cur_uv = 800000;
		mutex_lock(&kirin710_ip_reg_lock);
		reg->chan = kirin710_get_ip_reg_chan_locked();
		mutex_unlock(&kirin710_ip_reg_lock);
		if (IS_ERR(reg->chan)) {
			of_node_put(np);
			break;
		}

		desc->name = "g3d";
		desc->type = REGULATOR_VOLTAGE;
		desc->owner = THIS_MODULE;
		desc->ops = &kirin710_g3d_reg_ops;
		desc->continuous_voltage_range = true;
		desc->min_uV = 700000;

		cfg.of_node = np;
		cfg.driver_data = reg;
		cfg.init_data = of_get_regulator_init_data(dev, np, desc);
		if (cfg.init_data) {
			((struct regulator_init_data *)cfg.init_data)->constraints.min_uV = 700000;
			((struct regulator_init_data *)cfg.init_data)->constraints.max_uV = 1200000;
			((struct regulator_init_data *)cfg.init_data)->constraints.valid_ops_mask |= REGULATOR_CHANGE_VOLTAGE;
		}
		rdev = devm_regulator_register(dev, desc, &cfg);
		if (!IS_ERR(rdev)) {
			fw_devlink_purge_absent_suppliers(of_fwnode_handle(np));
			pr_info("MARIE_GPU: registered g3d regulator (en=0x%x dis=0x%x)\n",
				reg->enable_cmd[0], reg->disable_cmd[0]);
		}
		of_node_put(np);
		break;
	}
}

EXPORT_SYMBOL_GPL(marie_register_gpu_power_deferred);

static int kirin710_clk_send(struct kirin710_dvfs *dvfs, u32 cmd, u32 arg)
{
	u32 msg[8] = { cmd, arg };
	int ret;

	if (!dvfs || !dvfs->channel)
		return -EPROBE_DEFER;
	mutex_lock(&kirin710_xfreq_lock);
	ret = mbox_send_message(dvfs->channel, msg);
	mutex_unlock(&kirin710_xfreq_lock);
	return ret < 0 ? ret : 0;
}

int kirin710_xfreq_send_mhz(u32 cmd0, u32 mhz)
{
	return kirin710_clk_send(marie_saved_dvfs, cmd0, mhz);
}
EXPORT_SYMBOL_GPL(kirin710_xfreq_send_mhz);

struct kirin710_bus_vote {
	struct clk_hw hw;
	struct kirin710_dvfs *dvfs;
	u32 enable[2], disable[2];
};

static int kirin710_bus_prepare(struct clk_hw *hw)
{
	struct kirin710_bus_vote *v = container_of(hw, struct kirin710_bus_vote, hw);
	struct clk_hw *parent = clk_hw_get_parent(hw);

	if (!parent || !clk_hw_get_rate(parent))
		return -EPROBE_DEFER;
	return kirin710_clk_send(v->dvfs, v->enable[0], v->enable[1]);
}

static void kirin710_bus_unprepare(struct clk_hw *hw)
{
	struct kirin710_bus_vote *v = container_of(hw, struct kirin710_bus_vote, hw);
	int ret;

	ret = kirin710_clk_send(v->dvfs, v->disable[0], v->disable[1]);
	if (ret)
		dev_warn(v->dvfs->dev, "failed to release vivobus clock: %d\n", ret);
}

static const struct clk_ops kirin710_bus_vote_ops = {
	.prepare = kirin710_bus_prepare,
	.unprepare = kirin710_bus_unprepare,
};

static int kirin710_register_vivobus_vote(struct kirin710_dvfs *dvfs)
{
	struct device *dev = dvfs->dev;
	struct device_node *np __free(device_node) = of_find_node_by_name(NULL, "clk_vivobus");
	struct clk_init_data init = { .ops = &kirin710_bus_vote_ops,
				      .flags = CLK_SET_RATE_PARENT };
	struct kirin710_bus_vote *vote;
	const char *parent;
	int ret;

	if (!np || !of_device_is_compatible(np, "hisilicon,interactive-clk"))
		return -ENOENT;
	vote = devm_kzalloc(dev, sizeof(*vote), GFP_KERNEL);
	if (!vote)
		return -ENOMEM;
	parent = of_clk_get_parent_name(np, 0);
	if (!parent || of_property_read_string(np, "clock-output-names", &init.name) ||
	    of_property_read_u32_array(np, "hisilicon,ipc-lpm3-cmd-en", vote->enable, 2) ||
	    of_property_read_u32_array(np, "hisilicon,ipc-lpm3-cmd-dis", vote->disable, 2))
		return -EINVAL;
	init.parent_names = &parent;
	init.num_parents = 1;
	vote->hw.init = &init;
	vote->dvfs = dvfs;
	ret = devm_clk_hw_register(dev, &vote->hw);
	if (ret)
		return ret;
	ret = of_clk_add_hw_provider(np, of_clk_hw_simple_get, &vote->hw);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, kirin710_dvfs_remove_provider, of_node_get(np));
}

int kirin710_ip_reg_send(u32 cmd0, u32 cmd1)
{
	u32 msg[8] = { cmd0, cmd1 };
	struct mbox_chan *chan;
	int ret;

	mutex_lock(&kirin710_ip_reg_lock);
	chan = kirin710_get_ip_reg_chan_locked();
	if (IS_ERR(chan)) {
		mutex_unlock(&kirin710_ip_reg_lock);
		return PTR_ERR(chan);
	}
	ret = mbox_send_message(chan, msg);
	mutex_unlock(&kirin710_ip_reg_lock);
	if (ret >= 0)
		usleep_range(1000, 2000);
	return ret < 0 ? ret : 0;
}
EXPORT_SYMBOL_GPL(kirin710_ip_reg_send);

static int kirin710_dvfs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct kirin710_dvfs *dvfs;
	struct resource *res;
	void *group;
	int ret;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;

	dvfs = devm_kzalloc(dev, sizeof(*dvfs), GFP_KERNEL);
	if (!dvfs)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;
	dvfs->dev = dev;
	dvfs->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!dvfs->base)
		return -ENOMEM;
	dvfs->size = resource_size(res);
	dvfs->lock = devm_hwspin_lock_request_specific(dev, KIRIN710_VOLT_LOCK);
	if (!dvfs->lock)
		return -EPROBE_DEFER;

	dvfs->client.dev = dev;
	dvfs->client.tx_block = true;
	dvfs->client.tx_tout = 300;
	dvfs->channel = kirin710_mbox_request_clk_channel(&dvfs->client);
	if (IS_ERR(dvfs->channel))
		return PTR_ERR(dvfs->channel);
	ret = devm_add_action_or_reset(dev, kirin710_dvfs_free_channel, dvfs->channel);
	if (ret)
		return ret;

	ret = kirin710_dvfs_register(dvfs, "pvp_usb2otg", "hclk_usb2otg",
				     GENMASK(13, 12), KIRIN710_FIXED_RATE);
	if (ret)
		return ret;

	/* Leave USB clock support available on boards without the secure clock. */
	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (group) {
		ret = kirin710_dvfs_register(dvfs, "pvp_secs", "clk_secs",
					     GENMASK(17, 16), KIRIN710_THERMAL_RATE);
		if (ret)
			devres_release_group(dev, group);
		else
			devres_remove_group(dev, group);
	} else {
		ret = -ENOMEM;
	}
	if (ret && ret != -ENOENT)
		dev_warn(dev, "could not register the secure processor clock: %d\n", ret);

	marie_saved_dvfs = dvfs;
	ret = kirin710_register_vivobus_vote(dvfs);
	if (ret && ret != -ENOENT)
		dev_warn(dev, "could not register vivobus clock: %d\n", ret);
	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (group) {
		ret = kirin710_dvfs_register(dvfs, "pvp_ispcpu", "clk_ispcpu",
					     GENMASK(7, 6), KIRIN710_PARENT_RATE);
		if (!ret)
			ret = kirin710_dvfs_register(dvfs, "pvp_ispfunc", "clk_ispfunc",
						     GENMASK(9, 8), KIRIN710_PARENT_RATE);
		if (ret)
			devres_release_group(dev, group);
		else
			devres_remove_group(dev, group);
	} else {
		ret = -ENOMEM;
	}
	if (ret && ret != -ENOENT)
		dev_warn(dev, "could not register ISP voltage votes: %d\n", ret);
	return 0;
}

static const struct of_device_id kirin710_usb_clk_match[] = {
	{ .compatible = "hisilicon,soc-peri-dvfs" },
	{ }
};
MODULE_DEVICE_TABLE(of, kirin710_usb_clk_match);

static struct platform_driver kirin710_usb_clk_driver = {
	.probe = kirin710_dvfs_probe,
	.driver = {
		.name = "kirin710-usb-clk",
		.of_match_table = kirin710_usb_clk_match,
	},
};
module_platform_driver(kirin710_usb_clk_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Kirin 710 USB and secure processor DVFS clocks");
