/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KIRIN710_ISP_RPMSG_H
#define _KIRIN710_ISP_RPMSG_H

#include <linux/types.h>

struct device;
struct mbox_chan;
struct hisp120_link;
struct fw_rsc_vdev;

struct hisp120_dma_buffer {
	void *va;
	dma_addr_t dma;
	u32 da, size;
};

struct hisp120_link *hisp120_link_register(struct device *dev, struct mbox_chan *tx,
					   struct hisp120_dma_buffer ipc[3]);
void hisp120_link_rx(struct hisp120_link *link, u32 id);
void hisp120_link_start(struct hisp120_link *link);
void hisp120_link_write_config(struct hisp120_link *link, struct fw_rsc_vdev *vdev);
void hisp120_link_quiesce(struct hisp120_link *link);
int hisp120_link_wait_service(struct hisp120_link *link);
int hisp120_register_rpmsg_driver(void);
void hisp120_unregister_rpmsg_driver(void);
void hisp120_link_unregister(struct hisp120_link *link);

#endif
