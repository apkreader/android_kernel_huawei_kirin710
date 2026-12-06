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

#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include "product_config.h"
#include "hi_efuse.h"
#include "bsp_efuse.h"

#include "securec.h"
#include "bsp_shared_ddr.h"

#include "mdrv_efuse.h"
#include <bsp_print.h>
#define THIS_MODU mod_efuse
#include <mdrv.h>
#include "../../adrv/adrv.h"

#include <soc_onchiprom.h>



#include <linux/arm-smccc.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/mutex.h>

/* Kirin 710 BL31 ABI, global_ddr_map.h and hisi_efuse.c. */
#define KIRIN710_BL31_SHMEM 0x13561000
#define KIRIN710_EFUSE_OFFSET 0x800
static DEFINE_MUTEX(efuse_read_lock);

static int kirin710_read_id(unsigned char *buf, int length, u32 function, int limit)
{
    struct device_node *np;
    struct arm_smccc_res res;
    void __iomem *io;
    u32 region[2];
    int ret;

    if (!buf || length <= 0 || length > limit)
        return -EINVAL;
    if (!of_machine_is_compatible("hisilicon,kirin710"))
        return -ENODEV;
    np = of_find_compatible_node(NULL, NULL, "hisi,share-memory-efuse");
    if (!np)
        return -ENODEV;
    ret = of_property_read_u32_array(np, "reg", region, 2);
    of_node_put(np);
    if (ret || region[0] != KIRIN710_EFUSE_OFFSET || region[1] < length)
        return -EINVAL;

    mutex_lock(&efuse_read_lock);
    io = ioremap(KIRIN710_BL31_SHMEM + region[0], length);
    if (!io) {
        ret = -ENOMEM;
    } else {
        arm_smccc_smc(function, KIRIN710_BL31_SHMEM + region[0], length,
                      0, 0, 0, 0, 0, &res);
        ret = (int)res.a0;
        if (!ret)
            memcpy_fromio(buf, io, length);
        iounmap(io);
    }
    mutex_unlock(&efuse_read_lock);
    return ret;
}

int mdrv_efuse_get_dieid(unsigned char *buf, int length)
{
    return kirin710_read_id(buf, length, 0xc5000001, 20);
}
EXPORT_SYMBOL(mdrv_efuse_get_dieid);

int mdrv_efuse_get_chipid(unsigned char *buf, int length)
{
    return kirin710_read_id(buf, length, 0xc5000002, 8);
}
EXPORT_SYMBOL(mdrv_efuse_get_chipid);

int mdrv_efuse_ioctl(int cmd, int arg, unsigned char *buf, int len)
{
    return -EOPNOTSUPP;
}
EXPORT_SYMBOL(mdrv_efuse_ioctl);
