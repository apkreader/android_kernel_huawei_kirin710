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
 #include <linux/blkdev.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mutex.h>
#include <mdrv_sd.h>

enum sd_at_error {
	SD_AT_NO_MEDIA,
	SD_AT_INIT_FAILED,
	SD_AT_UNSUPPORTED,
	SD_AT_INVALID_SECTOR,
	SD_AT_FAILED,
	SD_AT_OK,
};

enum sd_at_status {
	SD_AT_IDLE,
	SD_AT_BUSY,
	SD_AT_ERROR,
};

static DEFINE_MUTEX(sd_at_lock);
static unsigned int sd_at_status;

unsigned int mdrv_sd_get_opptstatus(void)
{
	return READ_ONCE(sd_at_status);
}

unsigned int mdrv_sd_at_process(unsigned int op, unsigned int sector,
				unsigned int data, unsigned char *buf,
				unsigned int *err)
{
	struct block_device *bdev;
	struct mmc_card *card;
	struct device *parent;
	struct file *file;
	loff_t pos = (loff_t)sector << SECTOR_SHIFT;

	if (!err)
		return 1;
	if (!mutex_trylock(&sd_at_lock)) {
		*err = SD_AT_FAILED;
		return 1;
	}

	WRITE_ONCE(sd_at_status, SD_AT_BUSY);
	*err = SD_AT_UNSUPPORTED;
	/* Production builds expose read-only removable SD diagnostics. */
	if (op != SD_MMC_OPRT_READ || !buf)
		goto out;

	file = bdev_file_open_by_dev(MKDEV(MMC_BLOCK_MAJOR, 0), BLK_OPEN_READ,
				     NULL, NULL);
	if (IS_ERR(file)) {
		*err = PTR_ERR(file) == -ENXIO || PTR_ERR(file) == -ENOMEDIUM ?
			SD_AT_NO_MEDIA : SD_AT_INIT_FAILED;
		goto out;
	}

	bdev = file_bdev(file);
	parent = disk_to_dev(bdev->bd_disk)->parent;
	*err = SD_AT_NO_MEDIA;
	if (!parent || !parent->bus || strcmp(parent->bus->name, "mmc"))
		goto put;
	card = container_of(parent, struct mmc_card, dev);
	if (!mmc_card_sd(card) || !mmc_card_is_removable(card->host))
		goto put;
	*err = SD_AT_INVALID_SECTOR;
	if (sector >= bdev_nr_sectors(bdev))
		goto put;
	*err = kernel_read(file, buf, SECTOR_SIZE, &pos) == SECTOR_SIZE ?
		SD_AT_OK : SD_AT_FAILED;
put:
	fput(file);
out:
	WRITE_ONCE(sd_at_status, *err == SD_AT_OK ? SD_AT_IDLE : SD_AT_ERROR);
	mutex_unlock(&sd_at_lock);
	return *err != SD_AT_OK;
}
