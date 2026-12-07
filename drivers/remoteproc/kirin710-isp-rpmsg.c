// SPDX-License-Identifier: GPL-2.0-only
#include <linux/mailbox_client.h>
#include <linux/completion.h>
#include <linux/pci_ids.h>
#include <linux/remoteproc.h>
#include <linux/rpmsg/char.h>
#include <linux/rpmsg/virtio-pool.h>
#include <linux/rpmsg.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <linux/workqueue.h>
#include "kirin710-isp-rpmsg.h"

struct hisp120_link {
	struct virtio_device vdev;
	struct virtio_rpmsg_pool pool;
	struct hisp120_dma_buffer *ipc;
	struct mbox_chan *tx;
	struct work_struct work;
	spinlock_t lock;
	unsigned long pending_rx, pending_tx;
	bool running;
	u8 status;
	struct virtqueue *vq[2];
	struct completion service_ready;
};

static struct hisp120_link *to_link(struct virtio_device *vdev)
{
	return container_of(vdev, struct hisp120_link, vdev);
}

static void hisp120_link_work(struct work_struct *work)
{
	struct hisp120_link *link = container_of(work, struct hisp120_link, work);
	unsigned long flags, rx, tx;
	unsigned int i;

	spin_lock_irqsave(&link->lock, flags);
	rx = link->pending_rx;
	tx = link->pending_tx;
	link->pending_rx = 0;
	link->pending_tx = 0;
	spin_unlock_irqrestore(&link->lock, flags);
	for (i = 0; i < ARRAY_SIZE(link->vq); i++) {
		if (test_bit(i, &rx) && link->vq[i])
			vring_interrupt(0, link->vq[i]);
		if (test_bit(i, &tx)) {
			u32 msg[8] = { i };
			int ret = mbox_send_message(link->tx, msg);

			if (ret < 0)
				dev_err_ratelimited(&link->vdev.dev, "queue %u doorbell: %d\n", i, ret);
		}
	}
}

void hisp120_link_rx(struct hisp120_link *link, u32 id)
{
	unsigned long flags;

	if (id >= ARRAY_SIZE(link->vq))
		return;
	spin_lock_irqsave(&link->lock, flags);
	set_bit(id, &link->pending_rx);
	if (link->running)
		schedule_work(&link->work);
	spin_unlock_irqrestore(&link->lock, flags);
}

static bool hisp120_notify(struct virtqueue *vq)
{
	struct hisp120_link *link = to_link(vq->vdev);
	unsigned long flags;

	spin_lock_irqsave(&link->lock, flags);
	set_bit(vq->index, &link->pending_tx);
	if (link->running)
		schedule_work(&link->work);
	spin_unlock_irqrestore(&link->lock, flags);
	return true;
}

void hisp120_link_quiesce(struct hisp120_link *link)
{
	unsigned long flags;

	spin_lock_irqsave(&link->lock, flags);
	link->running = false;
	spin_unlock_irqrestore(&link->lock, flags);
	cancel_work_sync(&link->work);
}

static void hisp120_del_vqs(struct virtio_device *vdev)
{
	struct hisp120_link *link = to_link(vdev);
	unsigned int i;

	hisp120_link_quiesce(link);
	for (i = 0; i < ARRAY_SIZE(link->vq); i++) {
		if (link->vq[i])
			vring_del_virtqueue(link->vq[i]);
		link->vq[i] = NULL;
	}
}

static int hisp120_find_vqs(struct virtio_device *vdev, unsigned int count,
			    struct virtqueue *vqs[], struct virtqueue_info info[],
			    struct irq_affinity *desc)
{
	struct hisp120_link *link = to_link(vdev);
	unsigned int i;

	if (count != ARRAY_SIZE(link->vq))
		return -EINVAL;
	for (i = 0; i < count; i++) {
		memset(link->ipc[i].va, 0, link->ipc[i].size);
		vqs[i] = vring_new_virtqueue(i, 256, SZ_4K, vdev, false, info[i].ctx,
					     link->ipc[i].va, hisp120_notify,
					     info[i].callback, info[i].name);
		if (!vqs[i]) {
			hisp120_del_vqs(vdev);
			return -ENOMEM;
		}
		link->vq[i] = vqs[i];
	}
	return 0;
}

static u64 hisp120_features(struct virtio_device *vdev)
{
	return BIT_ULL(0); /* VIRTIO_RPMSG_F_NS */
}

static int hisp120_finalize(struct virtio_device *vdev)
{
	vring_transport_features(vdev);
	return 0;
}

static u8 hisp120_status(struct virtio_device *vdev)
{
	return READ_ONCE(to_link(vdev)->status);
}

static void hisp120_set_status(struct virtio_device *vdev, u8 status)
{
	WRITE_ONCE(to_link(vdev)->status, status);
}

static void hisp120_reset(struct virtio_device *vdev)
{
	hisp120_set_status(vdev, 0);
}

static const struct virtio_config_ops hisp120_config = {
	.get_features = hisp120_features, .finalize_features = hisp120_finalize,
	.get_status = hisp120_status, .set_status = hisp120_set_status, .reset = hisp120_reset,
	.find_vqs = hisp120_find_vqs, .del_vqs = hisp120_del_vqs,
};

static void hisp120_link_release(struct device *dev)
{
	kfree(to_link(dev_to_virtio(dev)));
}

struct hisp120_link *hisp120_link_register(struct device *dev, struct mbox_chan *tx,
					   struct hisp120_dma_buffer ipc[3])
{
	struct hisp120_link *link = kzalloc(sizeof(*link), GFP_KERNEL);
	int ret;

	if (!link)
		return ERR_PTR(-ENOMEM);
	spin_lock_init(&link->lock);
	init_completion(&link->service_ready);
	INIT_WORK(&link->work, hisp120_link_work);
	link->tx = tx;
	link->ipc = ipc;
	link->pool.va = ipc[2].va;
	link->pool.remote_addr = ipc[2].da;
	link->pool.size = ipc[2].size;
	link->vdev.dev.platform_data = &link->pool;
	link->vdev.dev.parent = dev;
	link->vdev.dev.release = hisp120_link_release;
	link->vdev.config = &hisp120_config;
	link->vdev.id.device = VIRTIO_ID_RPMSG;
	link->vdev.id.vendor = PCI_VENDOR_ID_HUAWEI;
	ret = register_virtio_device(&link->vdev);
	if (ret) {
		put_device(&link->vdev.dev);
		return ERR_PTR(ret);
	}
	if (!(hisp120_status(&link->vdev) & VIRTIO_CONFIG_S_DRIVER_OK)) {
		unregister_virtio_device(&link->vdev);
		return ERR_PTR(-ENODEV);
	}
	return link;
}

void hisp120_link_start(struct hisp120_link *link)
{
	unsigned long flags;

	spin_lock_irqsave(&link->lock, flags);
	link->running = true;
	if (link->pending_tx || link->pending_rx)
		schedule_work(&link->work);
	spin_unlock_irqrestore(&link->lock, flags);
}

void hisp120_link_write_config(struct hisp120_link *link, struct fw_rsc_vdev *vdev)
{
	unsigned int i;

	vdev->gfeatures = (u32)link->vdev.features;
	vdev->status = hisp120_status(&link->vdev);
	for (i = 0; i < ARRAY_SIZE(link->vq); i++)
		vdev->vring[i].notifyid = i;
}

void hisp120_link_unregister(struct hisp120_link *link)
{
	unregister_virtio_device(&link->vdev);
}

static int hisp120_service_probe(struct rpmsg_device *rpdev)
{
	struct rpmsg_channel_info channel = {
		.name = "hisp120-camera",
		.src = RPMSG_ADDR_ANY,
		.dst = rpdev->dst,
	};
	struct virtio_device *vdev;
	int ret;

	if (!is_virtio_device(rpdev->dev.parent))
		return -ENODEV;
	vdev = dev_to_virtio(rpdev->dev.parent);
	if (vdev->config != &hisp120_config)
		return -ENODEV;
	ret = rpmsg_chrdev_eptdev_create_named(rpdev, &rpdev->dev, channel, "rpmsg-hisi0");
	if (ret)
		return ret;
	complete(&to_link(vdev)->service_ready);
	return 0;
}

static void hisp120_service_remove(struct rpmsg_device *rpdev)
{
	device_for_each_child(&rpdev->dev, NULL, rpmsg_chrdev_eptdev_destroy);
}

static const struct rpmsg_device_id hisp120_service_ids[] = {
	{ .name = "rpmsg-hisi" }, {}
};

static struct rpmsg_driver hisp120_service_driver = {
	.drv.name = "hisp120-camera",
	.id_table = hisp120_service_ids,
	.probe = hisp120_service_probe,
	.remove = hisp120_service_remove,
};

int hisp120_register_rpmsg_driver(void)
{
	return register_rpmsg_driver(&hisp120_service_driver);
}

void hisp120_unregister_rpmsg_driver(void)
{
	unregister_rpmsg_driver(&hisp120_service_driver);
}

int hisp120_link_wait_service(struct hisp120_link *link)
{
	if (!wait_for_completion_timeout(&link->service_ready, msecs_to_jiffies(5000)))
		return -ETIMEDOUT;

	return 0;
}
