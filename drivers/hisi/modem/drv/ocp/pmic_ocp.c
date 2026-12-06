/*
 * Copyright (C) Huawei Technologies Co., Ltd. 2012-2015. All rights reserved.
 * foss@huawei.com
 *
 * If distributed as part of the Linux kernel, the following license terms
 * apply:
 *
 * * This program is free software; you can redistribute it and/or modify
 * * it under the terms of the GNU General Public License version 2 and 
 * * only version 2 as published by the Free Software Foundation.
 * *
 * * This program is distributed in the hope that it will be useful,
 * * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * * GNU General Public License for more details.
 * *
 * * You should have received a copy of the GNU General Public License
 * * along with this program; if not, write to the Free Software
 * * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307, USA
 *
 * Otherwise, the following license terms apply:
 *
 * * Redistribution and use in source and binary forms, with or without
 * * modification, are permitted provided that the following conditions
 * * are met:
 * * 1) Redistributions of source code must retain the above copyright
 * *    notice, this list of conditions and the following disclaimer.
 * * 2) Redistributions in binary form must reproduce the above copyright
 * *    notice, this list of conditions and the following disclaimer in the
 * *    documentation and/or other materials provided with the distribution.
 * * 3) Neither the name of Huawei nor the names of its contributors may 
 * *    be used to endorse or promote products derived from this software 
 * *    without specific prior written permission.
 * 
 * * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <bsp_icc.h>

struct modem_ocp {
	struct notifier_block notifier;
	struct device *dev;
	u32 id;
};

static int modem_ocp_notify(struct notifier_block *nb, unsigned long event,
			    void *unused)
{
	struct modem_ocp *rail = container_of(nb, struct modem_ocp, notifier);
	u32 channel = ICC_CHN_IFC << 16 | IFC_RECV_FUNC_PMU_OCP;
	int ret;

	if (!(event & REGULATOR_EVENT_OVER_CURRENT))
		return NOTIFY_DONE;

	ret = bsp_icc_send(ICC_CPU_MODEM, channel, (u8 *)&rail->id, sizeof(rail->id));
	if (ret != sizeof(rail->id))
		dev_warn_ratelimited(rail->dev, "rail %u OCP notification failed (%d)\n",
				     rail->id, ret);
	return NOTIFY_OK;
}

static int modem_ocp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		struct regulator *supply;
		struct modem_ocp *rail;
		int ret;

		rail = devm_kzalloc(dev, sizeof(*rail), GFP_KERNEL);
		if (!rail)
			return -ENOMEM;
		ret = of_property_read_u32(child, "id", &rail->id);
		if (ret)
			return ret;
		supply = devm_regulator_get_optional(dev, child->name);
		if (IS_ERR(supply))
			return dev_err_probe(dev, PTR_ERR(supply),
					     "cannot monitor %pOFn\n", child);
		rail->dev = dev;
		rail->notifier.notifier_call = modem_ocp_notify;
		ret = devm_regulator_register_notifier(supply, &rail->notifier);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct of_device_id modem_ocp_match[] = {
	{ .compatible = "hisilicon,pmic_ocp_modem" },
	{}
};
MODULE_DEVICE_TABLE(of, modem_ocp_match);

static struct platform_driver modem_ocp_driver = {
	.probe = modem_ocp_probe,
	.driver = {
		.name = "balong-pmic-ocp",
		.of_match_table = modem_ocp_match,
	},
};
module_platform_driver(modem_ocp_driver);
