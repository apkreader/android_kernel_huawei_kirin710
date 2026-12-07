/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_RPMSG_VIRTIO_POOL_H
#define _LINUX_RPMSG_VIRTIO_POOL_H

#include <linux/types.h>

/* A host-owned coherent buffer pool already mapped into the remote processor. */
struct virtio_rpmsg_pool {
	void *va;
	dma_addr_t remote_addr;
	size_t size;
};

#endif
