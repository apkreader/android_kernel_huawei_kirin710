// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <huawei_platform/connectivity/huawei_gps.h>

static DEFINE_MUTEX(gps_ref_clk_lock);
static GPS_SET_REF_CLK_FUNC gps_ref_clk;

void register_gps_set_ref_clk_func(GPS_SET_REF_CLK_FUNC callback)
{
	mutex_lock(&gps_ref_clk_lock);
	gps_ref_clk = callback;
	mutex_unlock(&gps_ref_clk_lock);
}
EXPORT_SYMBOL_GPL(register_gps_set_ref_clk_func);

int set_gps_ref_clk_enable(bool enable, gps_modem_id_enum modem_id,
			   gps_rat_mode_enum rat_mode)
{
	int ret = -EOPNOTSUPP;

	mutex_lock(&gps_ref_clk_lock);
	if (gps_ref_clk)
		ret = gps_ref_clk(enable, modem_id, rat_mode);
	mutex_unlock(&gps_ref_clk_lock);
	return ret;
}
