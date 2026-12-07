// SPDX-License-Identifier: GPL-2.0-only
#include <linux/arm-smccc.h>
#include <linux/blkdev.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/devcoredump.h>
#include <linux/file.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/mailbox/kirin710.h>
#include <linux/mailbox_client.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <linux/vmalloc.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>
#include <uapi/linux/kirin710-isp.h>
#include "kirin710-isp-rpmsg.h"

/* The installed HISP120 loadbin contains 4 MiB of text and 8 MiB of data. */
#define HISP120_IMAGE_SIZE	(SZ_4M + SZ_8M)
#define HISP120_TEXT_SIZE	SZ_4M
#define HISP120_MEMORY_SIZE	SZ_16M
#define HISP120_RSC_DYNAMIC	6
#define HISP120_BOOTWARE_SIZE	(SZ_64K - SZ_4K)

/* The order in Huawei's clock-value and clkdis-dvfs properties. */
static const char * const isp_clk_names[] = { "ispcpu", "ispfunc", "ispi2c" };

/* Prefix shared with Huawei HISP120 bootware, in the last page of the boot area. */
struct hisp120_shared_params {
	u32 platform_id, local_timer, perf_power;
	u32 rdr_enable, rdr_enable_type;
	u8 irq[64];
	u32 log_flush, log_head_size, log_cache_write;
	u32 boot_status, fw_status, log_switch;
	u64 boot_pa, pgtable_pa;
	u64 coresight_da, coresight_va;
	u32 perf_switch;
	u64 perf_addr;
	u32 coredump_addr, exc_flag;
	u64 mdc_pa, smmu_error_pa;
	u32 monitor_addr[4], monitor_ctrl, monitor_pa_va, monitor_hit;
	u32 clock_hz[7];
	u8 isp_efuse;
};

struct hisp120_camera {
	struct v4l2_device v4l2;
	struct v4l2_subdev sd;
	struct mutex lock;
	struct device *dev;
	unsigned int users;
};

struct kirin710_isp {
	struct regulator *clockdep;
	struct regulator *core;
	struct pinctrl *pins;
	struct pinctrl_state *pins_active, *pins_idle;
	struct clk *clks[ARRAY_SIZE(isp_clk_names)];
	u32 active_hz[ARRAY_SIZE(isp_clk_names)];
	u32 idle_hz[ARRAY_SIZE(isp_clk_names)];
	void *firmware;
	const void *loadbin;
	void *boot_area;
	dma_addr_t boot_dma;
	struct sg_table firmware_sg;
	struct io_pgtable_ops *pgtable;
	phys_addr_t pgtable_base;
	/* Two vrings, RPMsg buffers and the firmware log. */
	struct hisp120_dma_buffer ipc[4];
	struct hisp120_dma_buffer *workspace;
	u32 workspace_addr;
	bool calibration_loaded;
	struct platform_device *sensor;
	struct mbox_client mbox;
	struct mbox_chan *tx, *rx;
	void __iomem *vivobus;
	void __iomem *power_status;
	void __iomem *core_regs;
	u32 qos_count;
	u32 qos_offset[64], qos_value[64];
	struct hisp120_camera *camera;
	spinlock_t link_lock;
	struct hisp120_link *link;
	bool core_on;
	bool dump_rdr;
	u32 vdev_offset;
};

static void kirin710_isp_rx(struct mbox_client *client, void *data)
{
	const u32 *words = data;
	struct kirin710_isp *isp = container_of(client, struct kirin710_isp, mbox);
	unsigned long flags;

	if (words[0] == 0xffffff02)
		dev_err_ratelimited(client->dev, "ISP firmware reported a crash\n");
	spin_lock_irqsave(&isp->link_lock, flags);
	if (isp->link)
		hisp120_link_rx(isp->link, words[0]);
	spin_unlock_irqrestore(&isp->link_lock, flags);
}

static void kirin710_isp_put_channel(void *chan)
{
	mbox_free_channel(chan);
}

static int kirin710_isp_get_bus(struct platform_device *pdev, struct kirin710_isp *isp)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	unsigned int i;
	int ret;

	/* CRGPERI is shared with the clock controller. Only map PERPWRSTAT. */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < 0x15c)
		return -EINVAL;
	isp->power_status = devm_ioremap(dev, res->start + 0x158, sizeof(u32));
	if (!isp->power_status)
		return -ENOMEM;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!res || resource_size(res) < 0x184000)
		return -EINVAL;
	/* The SMMU interrupt and watchdog nodes share the ISP register aperture. */
	isp->core_regs = devm_ioremap(dev, res->start, resource_size(res));
	if (!isp->core_regs)
		return -ENOMEM;
	/* Register bank 5 in the Huawei ISP binding is VIVOBUS. */
	isp->vivobus = devm_platform_get_and_ioremap_resource(pdev, 5, &res);
	if (IS_ERR(isp->vivobus))
		return PTR_ERR(isp->vivobus);
	if (of_property_read_u32(dev->of_node, "qos-num", &isp->qos_count) ||
	    !isp->qos_count || isp->qos_count > ARRAY_SIZE(isp->qos_offset) ||
	    of_property_read_u32_array(dev->of_node, "qos-offset", isp->qos_offset, isp->qos_count) ||
	    of_property_read_u32_array(dev->of_node, "qos-value", isp->qos_value, isp->qos_count))
		return -EINVAL;
	for (i = 0; i < isp->qos_count; i++) {
		if (!IS_ALIGNED(isp->qos_offset[i], sizeof(u32)) ||
		    (u64)isp->qos_offset[i] + sizeof(u32) > resource_size(res))
			return -EINVAL;
	}
	isp->mbox.dev = dev;
	isp->mbox.rx_callback = kirin710_isp_rx;
	isp->mbox.tx_block = true;
	isp->mbox.tx_tout = 100;
	isp->rx = kirin710_mbox_request_channel(&isp->mbox, 8);
	if (IS_ERR(isp->rx))
		return dev_err_probe(dev, PTR_ERR(isp->rx), "getting ISP receive mailbox\n");
	ret = devm_add_action_or_reset(dev, kirin710_isp_put_channel, isp->rx);
	if (ret)
		return ret;
	isp->tx = kirin710_mbox_request_channel(&isp->mbox, 23);
	if (IS_ERR(isp->tx))
		return dev_err_probe(dev, PTR_ERR(isp->tx), "getting ISP transmit mailbox\n");
	return devm_add_action_or_reset(dev, kirin710_isp_put_channel, isp->tx);
}

static int kirin710_isp_map_page(struct io_pgtable_ops *ops, u32 da, dma_addr_t dma, int prot)
{
	size_t mapped = 0;
	int ret;

	ret = ops->map_pages(ops, da, dma, SZ_4K, 1, prot, GFP_KERNEL, &mapped);
	if (ret)
		return ret;
	if (mapped != SZ_4K || ops->iova_to_phys(ops, da) != dma)
		return -EIO;
	return 0;
}

static void *kirin710_isp_alloc_table(void *cookie, size_t size, gfp_t gfp)
{
	return (void *)__get_free_pages(gfp | GFP_DMA32 | __GFP_ZERO, get_order(size));
}

static void kirin710_isp_free_table(void *cookie, void *table, size_t size)
{
	free_pages((unsigned long)table, get_order(size));
}

#define HISP120_POOL_SIZE SZ_128M
#define HISP120_POOL_CHUNK SZ_64K
#define HISP120_POOL_CHUNKS (HISP120_POOL_SIZE / HISP120_POOL_CHUNK)
#define HISP120_PROFILE_OFFSET (HISP120_POOL_SIZE - SZ_2M)

static void kirin710_isp_free_ipc(struct device *dev, struct kirin710_isp *isp)
{
	unsigned int i;

	if (isp->workspace) {
		for (i = 0; i < HISP120_POOL_CHUNKS; i++) {
			struct hisp120_dma_buffer *chunk = &isp->workspace[i];

			if (chunk->va)
				dma_free_coherent(dev, HISP120_POOL_CHUNK, chunk->va, chunk->dma);
		}
		kvfree(isp->workspace);
		isp->workspace = NULL;
	}
	for (i = 0; i < ARRAY_SIZE(isp->ipc); i++) {
		struct hisp120_dma_buffer *buf = &isp->ipc[i];

		if (buf->va) {
			dma_free_coherent(dev, buf->size, buf->va, buf->dma);
			buf->va = NULL;
		}
	}
}

static int kirin710_isp_alloc_ipc(struct device *dev, struct kirin710_isp *isp)
{
	static const char * const names[] = {
		"a7-vaddr-vr0", "a7-vaddr-vr1", "a7-vaddr-vq", "a7-vaddr-rdr",
	};
	static const u32 sizes[] = { 3 * SZ_4K, 3 * SZ_4K, SZ_256K, SZ_256K };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(isp->ipc); i++) {
		struct hisp120_dma_buffer *buf = &isp->ipc[i];
		u32 range[2], offset;
		int ret;

		ret = of_property_read_u32_array(dev->of_node, names[i], range, 2);
		if (ret || range[1] != sizes[i])
			return -EINVAL;
		buf->da = range[0];
		buf->size = range[1];
		buf->va = dma_alloc_coherent(dev, buf->size, &buf->dma, GFP_KERNEL);
		if (!buf->va)
			return -ENOMEM;
		for (offset = 0; offset < buf->size; offset += SZ_4K) {
			ret = kirin710_isp_map_page(isp->pgtable, buf->da + offset,
						   buf->dma + offset,
						   IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC |
						   (i == 3 ? IOMMU_CACHE : 0));
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int hisp120_map_workspace(struct device *dev, struct kirin710_isp *isp)
{
	unsigned int i;
	u32 size;

	if (of_property_read_u32(dev->of_node, "isp-iova-start", &isp->workspace_addr) ||
	    of_property_read_u32(dev->of_node, "isp-iova-size", &size) ||
	    size < HISP120_POOL_SIZE || !IS_ALIGNED(isp->workspace_addr, HISP120_POOL_SIZE) ||
	    isp->workspace_addr > U32_MAX - HISP120_POOL_SIZE)
		return -EINVAL;
	isp->workspace = kvcalloc(HISP120_POOL_CHUNKS, sizeof(*isp->workspace), GFP_KERNEL);
	if (!isp->workspace)
		return -ENOMEM;
	for (i = 0; i < HISP120_POOL_CHUNKS; i++) {
		struct hisp120_dma_buffer *chunk = &isp->workspace[i];
		u32 da = isp->workspace_addr + i * HISP120_POOL_CHUNK;
		unsigned int offset;

		chunk->va = dma_alloc_coherent(dev, HISP120_POOL_CHUNK, &chunk->dma, GFP_KERNEL);
		if (!chunk->va)
			return -ENOMEM;
		for (offset = 0; offset < HISP120_POOL_CHUNK; offset += SZ_4K) {
			int ret = kirin710_isp_map_page(isp->pgtable, da + offset,
					chunk->dma + offset, IOMMU_READ | IOMMU_WRITE |
					IOMMU_CACHE | IOMMU_NOEXEC);

			if (ret)
				return ret;
		}
	}
	return 0;
}

static int kirin710_isp_map_firmware(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	struct io_pgtable_cfg cfg = {
		.ias = 32, .oas = 32, .pgsize_bitmap = SZ_4K,
		.quirks = IO_PGTABLE_QUIRK_ARM_NS | IO_PGTABLE_QUIRK_HISP120,
		.iommu_dev = dev,
		.alloc = kirin710_isp_alloc_table,
		.free = kirin710_isp_free_table,
	};
	struct sg_dma_page_iter iter;
	struct page **pages;
	u32 text[2], data[2], boot[2], shared[2];
	unsigned int i, npages = HISP120_MEMORY_SIZE / PAGE_SIZE;
	u32 offset = 0;
	struct hisp120_shared_params *params = isp->boot_area + HISP120_BOOTWARE_SIZE;
	int ret;

	static_assert(offsetof(struct hisp120_shared_params, boot_pa) == 112);
	static_assert(offsetof(struct hisp120_shared_params, pgtable_pa) == 120);
	ret = of_property_read_u32(dev->of_node, "isp_local_timer", &params->local_timer);
	if (ret)
		return ret;
	if (PAGE_SIZE != SZ_4K ||
	    of_property_read_u32_array(dev->of_node, "a7-vaddr-text", text, 2) ||
	    of_property_read_u32_array(dev->of_node, "a7-vaddr-data", data, 2) ||
	    of_property_read_u32_array(dev->of_node, "a7-vaddr-boot", boot, 2) ||
	    of_property_read_u32_array(dev->of_node, "a7-vaddr-shrd", shared, 2) ||
	    boot[1] != SZ_64K || shared[1] != SZ_4K)
		return -EINVAL;
	pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;
	for (i = 0; i < npages; i++)
		pages[i] = vmalloc_to_page(isp->firmware + i * PAGE_SIZE);
	ret = sg_alloc_table_from_pages(&isp->firmware_sg, pages, npages, 0,
					HISP120_MEMORY_SIZE, GFP_KERNEL);
	kvfree(pages);
	if (ret)
		return ret;
	flush_kernel_vmap_range(isp->firmware, HISP120_MEMORY_SIZE);
	ret = dma_map_sgtable(dev, &isp->firmware_sg, DMA_BIDIRECTIONAL, 0);
	if (ret)
		goto free_sg;
	isp->pgtable = alloc_io_pgtable_ops(ARM_32_LPAE_S1, &cfg, isp);
	if (!isp->pgtable) {
		ret = -ENOMEM;
		goto unmap;
	}
	for_each_sgtable_dma_page(&isp->firmware_sg, &iter, 0) {
		bool code = offset < HISP120_TEXT_SIZE;
		u32 da = code ? text[0] + offset : data[0] + offset - HISP120_TEXT_SIZE;
		int prot = IOMMU_READ | IOMMU_CACHE;

		if (!code)
			prot |= IOMMU_WRITE | IOMMU_NOEXEC;
		ret = kirin710_isp_map_page(isp->pgtable, da, sg_page_iter_dma_address(&iter), prot);
		if (ret)
			goto free_table;
		offset += SZ_4K;
	}
	if (offset != HISP120_MEMORY_SIZE) {
		ret = -EINVAL;
		goto free_table;
	}
	for (i = 0; i < HISP120_BOOTWARE_SIZE; i += SZ_4K) {
		ret = kirin710_isp_map_page(isp->pgtable, boot[0] + i, isp->boot_dma + i,
					   IOMMU_READ | IOMMU_CACHE);
		if (ret)
			goto free_table;
	}
	ret = kirin710_isp_map_page(isp->pgtable, shared[0], isp->boot_dma + HISP120_BOOTWARE_SIZE,
				   IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC);
	if (!ret)
		ret = kirin710_isp_alloc_ipc(dev, isp);
	if (!ret)
		ret = hisp120_map_workspace(dev, isp);
	if (!ret) {
		isp->pgtable_base = cfg.arm_lpae_s1_cfg.ttbr;
		params->boot_pa = isp->boot_dma;
		params->pgtable_pa = isp->pgtable_base;
		params->rdr_enable = 1;
		params->rdr_enable_type = BIT(31) | BIT(1) | BIT(0);
		params->log_switch = BIT(31) | BIT(1) | BIT(0);
		dma_wmb();
		return 0;
	}
free_table:
	free_io_pgtable_ops(isp->pgtable);
	kirin710_isp_free_ipc(dev, isp);
	isp->pgtable = NULL;
unmap:
	dma_unmap_sgtable(dev, &isp->firmware_sg, DMA_BIDIRECTIONAL, 0);
free_sg:
	sg_free_table(&isp->firmware_sg);
	return ret;
}

static int kirin710_isp_check_vrings(struct device *dev, const struct fw_rsc_vdev *vdev,
				    size_t size)
{
	static const char * const properties[] = { "a7-vaddr-vr0", "a7-vaddr-vr1" };
	unsigned int i;

	if (size < struct_size(vdev, vring, ARRAY_SIZE(properties)) ||
	    vdev->id != VIRTIO_ID_RPMSG || vdev->num_of_vrings != ARRAY_SIZE(properties) ||
	    !(vdev->dfeatures & BIT(0)) || vdev->config_len || vdev->reserved[0] || vdev->reserved[1])
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(properties); i++) {
		const struct fw_rsc_vdev_vring *ring = &vdev->vring[i];
		u32 range[2];

		if (of_property_read_u32_array(dev->of_node, properties[i], range, 2) ||
		    ring->da != range[0] || ring->align != SZ_4K ||
		    ring->num != 256 ||
		    vring_size(ring->num, ring->align) > range[1])
			return -EINVAL;
	}
	return 0;
}

static int kirin710_isp_check_table(struct device *dev, const void *image)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	const struct resource_table *table;
	bool found_rpmsg = false;
	unsigned long segments = 0;
	u32 offset, size, i;

	/* Huawei firmware spells the offset property "offet". */
	if (of_property_read_u32(dev->of_node, "rsctable-mem-offet", &offset) ||
	    of_property_read_u32(dev->of_node, "rsctable-mem-size", &size) ||
	    !IS_ALIGNED(offset, sizeof(u32)) || size < sizeof(*table) ||
	    size > HISP120_TEXT_SIZE || offset > HISP120_TEXT_SIZE - size)
		return -EINVAL;
	table = image + offset;
	if (table->ver != 1 || table->reserved[0] || table->reserved[1] ||
	    struct_size(table, offset, table->num) > size)
		return -EINVAL;
	for (i = 0; i < table->num; i++) {
		const struct fw_rsc_hdr *hdr;
		u32 start = table->offset[i];
		u32 end = i + 1 == table->num ? size : table->offset[i + 1];

		if (!IS_ALIGNED(start, sizeof(u32)) || start < struct_size(table, offset, table->num) ||
		    end > size || end <= start || end - start < sizeof(*hdr))
			return -EINVAL;
		hdr = (const void *)table + start;
		if (hdr->type == HISP120_RSC_DYNAMIC) {
			/* Huawei's dynamic-memory descriptor uses the carveout wire layout. */
			const struct fw_rsc_carveout *mem = (const void *)(hdr + 1);
			static const char * const properties[] = { "a7-vaddr-text", "a7-vaddr-data" };
			u32 range[2], expected_len;
			unsigned int j;

			if (end - start - sizeof(*hdr) < sizeof(*mem) || mem->reserved)
				return -EINVAL;
			for (j = 0; j < ARRAY_SIZE(properties); j++) {
				if (of_property_read_u32_array(dev->of_node, properties[j], range, 2))
					return -EINVAL;
				if (mem->da != range[0])
					continue;
				expected_len = j ? HISP120_MEMORY_SIZE - HISP120_TEXT_SIZE :
						   HISP120_TEXT_SIZE;
				if (mem->len != range[1] || mem->len != expected_len ||
				    test_and_set_bit(j, &segments))
					return -EINVAL;
				break;
			}
			if (j == ARRAY_SIZE(properties))
				return -EINVAL;
		}
		if (hdr->type == RSC_VDEV) {
			if (found_rpmsg || kirin710_isp_check_vrings(dev, (const void *)(hdr + 1),
								   end - start - sizeof(*hdr)))
				return -EINVAL;
			isp->vdev_offset = offset + start + sizeof(*hdr);
			if (isp->vdev_offset > HISP120_BOOTWARE_SIZE -
					       struct_size((struct fw_rsc_vdev *)NULL, vring, 2))
				return -EINVAL;
			found_rpmsg = true;
		}
	}
	return found_rpmsg && segments == (BIT(0) | BIT(1)) ? 0 : -ENODEV;
}

static int hisp120_find_fw_partition(struct device *dev, void *data)
{
	struct file **file = data;

	if (dev->class && !strcmp(dev->class->name, "block")) {
		struct block_device *bdev = dev_to_bdev(dev);

		if (bdev_is_partition(bdev) && bdev->bd_meta_info &&
		    !strcmp(bdev->bd_meta_info->volname, "isp_firmware")) {
			*file = bdev_file_open_by_dev(dev->devt, BLK_OPEN_READ, NULL, NULL);
			return 1;
		}
	}
	return device_for_each_child(dev, data, hisp120_find_fw_partition);
}

static struct file *hisp120_open_fw_partition(void)
{
	struct device_node *node;
	struct platform_device *ufs;
	struct file *file = ERR_PTR(-ENODEV);

	/* Only the onboard UFS supplies firmware. Removable media is outside this tree. */
	node = of_find_compatible_node(NULL, NULL, "hisilicon,kirin-ufs");
	if (!node)
		return file;
	ufs = of_find_device_by_node(node);
	of_node_put(node);
	if (ufs) {
		device_for_each_child(&ufs->dev, &file, hisp120_find_fw_partition);
		put_device(&ufs->dev);
	}
	return file;
}

static void hisp120_free_loadbin(void *image)
{
	vfree(image);
}

static int hisp120_load_boot_image(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	struct block_device *bdev;
	struct file *file;
	loff_t pos = 0;
	ssize_t n;
	void *image;
	int ret;

	file = hisp120_open_fw_partition();
	if (IS_ERR(file))
		return PTR_ERR(file) == -ENODEV ? -EPROBE_DEFER : PTR_ERR(file);
	bdev = file_bdev(file);
	ret = -EINVAL;
	if (!bdev_is_partition(bdev) || !bdev->bd_meta_info ||
	    strcmp(bdev->bd_meta_info->volname, "isp_firmware") ||
	    bdev_nr_bytes(bdev) < HISP120_IMAGE_SIZE)
		goto close;
	image = vmalloc(HISP120_IMAGE_SIZE);
	if (!image) {
		ret = -ENOMEM;
		goto close;
	}
	ret = devm_add_action_or_reset(dev, hisp120_free_loadbin, image);
	if (ret)
		goto close;
	while (pos < HISP120_IMAGE_SIZE) {
		n = kernel_read(file, image + pos, HISP120_IMAGE_SIZE - pos, &pos);
		if (n <= 0) {
			ret = n ?: -EIO;
			goto close;
		}
	}
	ret = kirin710_isp_check_table(dev, image);
	if (!ret)
		isp->loadbin = image;
close:
	fput(file);
	return ret;
}

static int kirin710_isp_read_firmware(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	void *image;
	int ret;

	/* Each session starts with pristine firmware data and a zeroed BSS. */
	image = __vmalloc(HISP120_MEMORY_SIZE, GFP_KERNEL | GFP_DMA32 | __GFP_ZERO);
	if (!image)
		return -ENOMEM;
	memcpy(image, isp->loadbin, HISP120_IMAGE_SIZE);
	isp->boot_area = dma_alloc_coherent(dev, SZ_64K, &isp->boot_dma, GFP_KERNEL);
	if (!isp->boot_area) {
		ret = -ENOMEM;
		goto free_image;
	}
	if (!IS_ALIGNED(isp->boot_dma, SZ_64K)) {
		dma_free_coherent(dev, SZ_64K, isp->boot_area, isp->boot_dma);
		isp->boot_area = NULL;
		ret = -ERANGE;
		goto free_image;
	}
	/* The last page is the shared parameter area and must start zeroed. */
	memcpy(isp->boot_area, image, HISP120_BOOTWARE_SIZE);
	isp->firmware = image;
	ret = kirin710_isp_map_firmware(dev);
	if (ret) {
		dma_free_coherent(dev, SZ_64K, isp->boot_area, isp->boot_dma);
		isp->boot_area = NULL;
		isp->firmware = NULL;
		goto free_image;
	}
	return 0;
free_image:
	vfree(image);
	return ret;
}

static void kirin710_isp_free_firmware(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);

	free_io_pgtable_ops(isp->pgtable);
	kirin710_isp_free_ipc(dev, isp);
	isp->pgtable = NULL;
	isp->pgtable_base = 0;
	dma_unmap_sgtable(dev, &isp->firmware_sg, DMA_BIDIRECTIONAL, 0);
	sg_free_table(&isp->firmware_sg);
	dma_free_coherent(dev, SZ_64K, isp->boot_area, isp->boot_dma);
	isp->boot_area = NULL;
	vfree(isp->firmware);
	isp->firmware = NULL;
}

static int kirin710_isp_start_clocks(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	unsigned long old_hz[ARRAY_SIZE(isp_clk_names)];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(isp->clks); i++) {
		old_hz[i] = clk_get_rate(isp->clks[i]);
		ret = clk_set_rate(isp->clks[i], isp->active_hz[i]);
		if (ret)
			goto unwind;
		ret = clk_prepare_enable(isp->clks[i]);
		if (ret) {
			clk_set_rate(isp->clks[i], old_hz[i]);
			goto unwind;
		}
	}
	return 0;

unwind:
	dev_err(dev, "starting %s at %u Hz: %d\n", isp_clk_names[i], isp->active_hz[i], ret);
	while (i--) {
		clk_disable_unprepare(isp->clks[i]);
		clk_set_rate(isp->clks[i], old_hz[i]);
	}
	return ret;
}

static void kirin710_isp_stop_clocks(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(isp->clks); i++) {
		int ret = clk_set_rate(isp->clks[i], isp->idle_hz[i]);

		if (ret)
			dev_warn(dev, "setting %s idle rate: %d\n", isp_clk_names[i], ret);
		clk_disable_unprepare(isp->clks[i]);
	}
}

/* Firmware services for the regular camera session (HISP120 NONSEC_CASE). */
#define HISP120_SET_NONSEC	0xc500ab26
#define HISP120_INIT_NS_SMMU	0xc500ab28
#define HISP120_MODULE_CLOCKS	0x20010
#define HISP120_CVDR_RT		0x22000
#define HISP120_CVDR_SRT	0x2e000
#define HISP120_SUBCTRL		0x183000

static int hisp120_firmware_call(u32 command, u64 value)
{
	struct arm_smccc_res res;

	arm_smccc_smc(command, value, 0, 0, 0, 0, 0, 0, &res);
	return (int)res.a0;
}

static int kirin710_isp_init_datapath(struct kirin710_isp *isp)
{
	void __iomem *regs = isp->core_regs;
	void __iomem *rt = regs + HISP120_CVDR_RT;
	void __iomem *srt = regs + HISP120_CVDR_SRT;
	void __iomem *ctrl = regs + HISP120_SUBCTRL;
	u32 gate;
	int ret;

	ret = hisp120_firmware_call(HISP120_SET_NONSEC, 0);
	if (ret)
		return ret;
	gate = readl(regs + HISP120_MODULE_CLOCKS) | BIT(22);
	writel(gate, regs + HISP120_MODULE_CLOCKS);
	ret = hisp120_firmware_call(HISP120_INIT_NS_SMMU, isp->pgtable_base);
	if (ret)
		return ret;
	/* JPEG encoder master IDs, followed by the RT and SRT clock gates. */
	writel(0xf, srt + 0xce4);
	writel(0xf, srt + 0xc44);
	gate = readl(regs + HISP120_MODULE_CLOCKS) | BIT(18) | BIT(5);
	writel(gate, regs + HISP120_MODULE_CLOCKS);
	writel(0x0b0b4001, rt);
	writel(0x0b132201, srt);
	writel(0xf8765432, rt + 0xc);
	writel(0xf8122334, rt + 0x10);
	writel(0xd0765432, srt + 0xc);
	writel(0xd0122334, srt + 0x10);
	/* Quiesce unused read/write ports and configure the JPEG read limiter. */
	writel(0x20000, srt + 0xa30);
	writel(0x20000, srt + 0xc8);
	writel(0x20000, srt + 0xd8);
	writel(0, srt + 0x1b8);
	writel(0x80060100, srt + 0xa10);
	writel(0x0f001111, srt + 0xa18);
	writel(0x26e10, ctrl + 0x190);
	writel(0x21f, ctrl + 0x194);
	writel(0x27210, ctrl + 0x198);
	writel(0x24e, ctrl + 0x19c);
	return 0;
}

static void hisp120_put_board(void *dev)
{
	put_device(dev);
}

static void hisp120_put_pins(void *pins)
{
	pinctrl_put(pins);
}

static int hisp120_get_pins(struct device *dev, struct kirin710_isp *isp)
{
	struct device_node *np;
	struct platform_device *board;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "huawei,hisi_isp120");
	if (!np)
		return -ENODEV;
	board = of_find_device_by_node(np);
	of_node_put(np);
	if (!board)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, hisp120_put_board, &board->dev);
	if (ret)
		return ret;
	isp->pins = pinctrl_get(&board->dev);
	if (IS_ERR(isp->pins))
		return PTR_ERR(isp->pins);
	ret = devm_add_action_or_reset(dev, hisp120_put_pins, isp->pins);
	if (ret)
		return ret;
	isp->pins_active = pinctrl_lookup_state(isp->pins, PINCTRL_STATE_DEFAULT);
	if (IS_ERR(isp->pins_active))
		return PTR_ERR(isp->pins_active);
	isp->pins_idle = pinctrl_lookup_state(isp->pins, PINCTRL_STATE_IDLE);
	return PTR_ERR_OR_ZERO(isp->pins_idle);
}

static int kirin710_isp_resume(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	int ret;

	ret = pinctrl_select_state(isp->pins, isp->pins_active);
	if (ret)
		return ret;
	ret = regulator_enable(isp->clockdep);
	if (!ret) {
		ret = kirin710_isp_start_clocks(dev);
		if (ret)
			regulator_disable(isp->clockdep);
	}
	if (ret)
		pinctrl_select_state(isp->pins, isp->pins_idle);
	return ret;
}

static int kirin710_isp_suspend(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	int ret;

	if (isp->core_on)
		return -EBUSY;
	ret = pinctrl_select_state(isp->pins, isp->pins_idle);
	if (ret)
		return ret;
	kirin710_isp_stop_clocks(dev);
	ret = regulator_disable(isp->clockdep);
	if (ret) {
		pinctrl_select_state(isp->pins, isp->pins_active);
		if (kirin710_isp_start_clocks(dev))
			dev_err(dev, "failed to restore ISP clocks\n");
	}
	return ret;
}

static int hisp120_stop_session(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	struct hisp120_shared_params *params = isp->boot_area + HISP120_BOOTWARE_SIZE;
	struct hisp120_link *link = isp->link;
	unsigned long flags;
	u32 status;
	int ret;

	if (link) {
		hisp120_link_quiesce(link);
		dev_info(dev, "ISP session ended: bootware %#x firmware %#x exception %#x\n",
			 READ_ONCE(params->boot_status), READ_ONCE(params->fw_status),
			 READ_ONCE(params->exc_flag));
		/* Stock HISP120 waits up to three seconds for the A7 idle flag. */
		read_poll_timeout(READ_ONCE, status, status & BIT(7), 10000, 3000000,
				  false, params->exc_flag);
	}
	if (isp->core_on) {
		ret = regulator_disable(isp->core);
		if (ret)
			return ret;
		ret = readl_poll_timeout(isp->power_status, status, !(status & BIT(0)), 10, 10000);
		if (ret) {
			dev_err(dev, "ISP still powered, retaining firmware memory (%#x)\n", status);
			if (regulator_enable(isp->core))
				dev_err(dev, "failed to restore ISP power vote\n");
			return ret;
		}
		isp->core_on = false;
	}
	spin_lock_irqsave(&isp->link_lock, flags);
	isp->link = NULL;
	spin_unlock_irqrestore(&isp->link_lock, flags);
	if (link)
		hisp120_link_unregister(link);
	if (isp->dump_rdr) {
		void *log = vmalloc(isp->ipc[3].size);

		if (log) {
			memcpy(log, isp->ipc[3].va, isp->ipc[3].size);
			dev_coredumpv(dev, log, isp->ipc[3].size, GFP_KERNEL);
		}
		isp->dump_rdr = false;
	}
	kirin710_isp_free_firmware(dev);
	if (isp->sensor) {
		pm_runtime_put_sync(&isp->sensor->dev);
		put_device(&isp->sensor->dev);
		isp->sensor = NULL;
	}
	isp->calibration_loaded = false;
	pm_runtime_put_sync(dev);
	return 0;
}

static int hisp120_start_session(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	struct hisp120_shared_params *params;
	struct hisp120_link *link;
	unsigned long flags;
	u32 status;
	unsigned int i;
	int ret;

	/* Retry a failed shutdown before allocating another address space. */
	if (isp->firmware) {
		ret = hisp120_stop_session(dev);
		if (ret)
			return ret;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	ret = kirin710_isp_read_firmware(dev);
	if (ret) {
		pm_runtime_put_sync(dev);
		return dev_err_probe(dev, ret, "loading camera firmware\n");
	}
	ret = regulator_enable(isp->core);
	if (ret)
		goto stop;
	isp->core_on = true;
	ret = readl_poll_timeout(isp->power_status, status,
				 (status & (BIT(0) | BIT(5))) == (BIT(0) | BIT(5)), 10, 10000);
	if (ret)
		goto stop;
	params = isp->boot_area + HISP120_BOOTWARE_SIZE;
	static_assert(offsetof(struct hisp120_shared_params, exc_flag) == 164);
	static_assert(offsetof(struct hisp120_shared_params, clock_hz) == 212);
	for (i = 0; i < ARRAY_SIZE(isp->clks); i++)
		params->clock_hz[i] = clk_get_rate(isp->clks[i]);
	for (i = 0; i < isp->qos_count; i++)
		writel(isp->qos_value[i], isp->vivobus + isp->qos_offset[i]);
	ret = kirin710_isp_init_datapath(isp);
	if (ret)
		goto stop;
	link = hisp120_link_register(dev, isp->tx, isp->ipc);
	if (IS_ERR(link)) {
		ret = PTR_ERR(link);
		goto stop;
	}
	spin_lock_irqsave(&isp->link_lock, flags);
	isp->link = link;
	spin_unlock_irqrestore(&isp->link_lock, flags);
	/* Firmware consumes the shared parameters and the receive descriptors on boot. */
	dma_sync_sgtable_for_cpu(dev, &isp->firmware_sg, DMA_BIDIRECTIONAL);
	hisp120_link_write_config(link, isp->firmware + isp->vdev_offset);
	hisp120_link_write_config(link, isp->boot_area + isp->vdev_offset);
	flush_kernel_vmap_range(isp->firmware + isp->vdev_offset,
				struct_size((struct fw_rsc_vdev *)NULL, vring, 2));
	dma_sync_sgtable_for_device(dev, &isp->firmware_sg, DMA_BIDIRECTIONAL);
	dma_wmb();
	writel(BIT(31) | (isp->boot_dma >> 16), isp->core_regs + HISP120_SUBCTRL + 0x40);
	ret = hisp120_firmware_call(0xc500ab27, 0); /* DISRESET_ISPCPU */
	if (ret)
		goto stop;
	hisp120_link_start(link);
	ret = hisp120_link_wait_service(link);
	dev_info(dev, "ISP startup: bootware %#x, firmware %#x\n",
		 READ_ONCE(params->boot_status), READ_ONCE(params->fw_status));
	if (!ret)
		return 0;
	isp->dump_rdr = true;
stop:
	dev_err(dev, "camera startup failed: %d\n", ret);
	if (hisp120_stop_session(dev))
		dev_err(dev, "camera shutdown incomplete\n");
	return ret < 0 ? ret : -EIO;
}

static const struct dev_pm_ops kirin710_isp_pm = {
	RUNTIME_PM_OPS(kirin710_isp_suspend, kirin710_isp_resume, NULL)
};

static int hisp120_camera_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct hisp120_camera *camera = container_of(sd, struct hisp120_camera, sd);
	int ret = 0;

	mutex_lock(&camera->lock);
	if (!camera->dev) {
		ret = -ENODEV;
	} else {
		if (!camera->users)
			ret = hisp120_start_session(camera->dev);
		if (!ret)
			camera->users++;
	}
	mutex_unlock(&camera->lock);
	return ret;
}

static int hisp120_camera_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct hisp120_camera *camera = container_of(sd, struct hisp120_camera, sd);

	mutex_lock(&camera->lock);
	if (camera->dev && !--camera->users)
		hisp120_stop_session(camera->dev);
	mutex_unlock(&camera->lock);
	return 0;
}

static const struct v4l2_subdev_internal_ops hisp120_camera_internal_ops = {
	.open = hisp120_camera_open,
	.close = hisp120_camera_close,
};

static int hisp120_read_output(struct kirin710_isp *isp,
			       const struct kirin710_isp_output *output)
{
	u8 __user *dst = u64_to_user_ptr(output->data);
	u32 remaining = output->length;
	u32 pos;

	static_assert(KIRIN710_ISP_OUTPUT_OFFSET + KIRIN710_ISP_OUTPUT_SIZE <=
		      HISP120_PROFILE_OFFSET);
	if (!isp->calibration_loaded)
		return -ENODATA;
	if (!remaining || output->offset >= KIRIN710_ISP_OUTPUT_SIZE ||
	    remaining > KIRIN710_ISP_OUTPUT_SIZE - output->offset)
		return -EINVAL;

	pos = KIRIN710_ISP_OUTPUT_OFFSET + output->offset;
	dma_rmb();
	while (remaining) {
		u32 within = pos % HISP120_POOL_CHUNK;
		u32 len = min_t(u32, remaining, HISP120_POOL_CHUNK - within);
		void *src = isp->workspace[pos / HISP120_POOL_CHUNK].va;

		if (copy_to_user(dst, src + within, len))
			return -EFAULT;
		remaining -= len;
		pos += len;
		dst += len;
	}
	return 0;
}

static int hisp120_select_sensor(struct kirin710_isp *isp, const struct kirin710_isp_sensor *sensor)
{
	struct device_node *node;

	if (isp->sensor)
		return -EBUSY;
	if (!memchr(sensor->model, 0, sizeof(sensor->model)) || !sensor->model[0])
		return -EINVAL;
	for_each_compatible_node(node, NULL, "huawei,sensor") {
		struct platform_device *pdev;
		const char *model;
		int ret;

		if (!of_device_is_available(node) ||
		    of_property_read_string(node, "huawei,sensor_name", &model) ||
		    strcmp(model, sensor->model))
			continue;
		pdev = of_find_device_by_node(node);
		of_node_put(node);
		if (!pdev)
			return -ENODEV;
		ret = pm_runtime_resume_and_get(&pdev->dev);
		if (ret < 0) {
			put_device(&pdev->dev);
			return ret;
		}
		isp->sensor = pdev;
		return 0;
	}
	return -ENODEV;
}

static long hisp120_camera_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct hisp120_camera *camera = container_of(sd, struct hisp120_camera, sd);
	struct kirin710_isp_calibration *profile = arg;
	const u8 __user *data;
	u32 copied = 0;
	struct kirin710_isp *isp;
	int ret = 0;

	if (cmd != KIRIN710_ISP_SET_CALIBRATION && cmd != KIRIN710_ISP_READ_OUTPUT &&
	    cmd != KIRIN710_ISP_SELECT_SENSOR)
		return -ENOIOCTLCMD;
	mutex_lock(&camera->lock);
	if (!camera->dev || !camera->users) {
		ret = -ENODEV;
		goto out;
	}
	isp = dev_get_drvdata(camera->dev);
	if (cmd == KIRIN710_ISP_SELECT_SENSOR) {
		ret = hisp120_select_sensor(isp, arg);
		goto out;
	}
	if (cmd == KIRIN710_ISP_READ_OUTPUT) {
		ret = hisp120_read_output(isp, arg);
		goto out;
	}
	data = u64_to_user_ptr(profile->data);
	if (!profile->length || profile->length > SZ_2M) {
		ret = -EINVAL;
		goto out;
	}
	if (isp->calibration_loaded) {
		ret = -EBUSY;
		goto out;
	}
	while (copied < profile->length) {
		u32 index = (HISP120_PROFILE_OFFSET + copied) / HISP120_POOL_CHUNK;
		u32 len = min_t(u32, HISP120_POOL_CHUNK, profile->length - copied);

		if (copy_from_user(isp->workspace[index].va, data + copied, len)) {
			ret = -EFAULT;
			goto out;
		}
		copied += len;
	}
	dma_wmb();
	profile->pool_addr = isp->workspace_addr;
	profile->pool_size = HISP120_POOL_SIZE;
	profile->isp_addr = isp->workspace_addr + HISP120_PROFILE_OFFSET;
	isp->calibration_loaded = true;
out:
	mutex_unlock(&camera->lock);
	return ret;
}

static const struct v4l2_subdev_core_ops hisp120_camera_core_ops = {
	.ioctl = hisp120_camera_ioctl,
};

static const struct v4l2_subdev_ops hisp120_camera_ops = {
	.core = &hisp120_camera_core_ops,
};

static void hisp120_camera_release(struct v4l2_device *v4l2)
{
	kfree(container_of(v4l2, struct hisp120_camera, v4l2));
}

static int hisp120_register_camera(struct device *dev, struct kirin710_isp *isp)
{
	struct hisp120_camera *camera = kzalloc(sizeof(*camera), GFP_KERNEL);
	int ret;

	if (!camera)
		return -ENOMEM;
	mutex_init(&camera->lock);
	camera->dev = dev;
	camera->v4l2.release = hisp120_camera_release;
	ret = v4l2_device_register(dev, &camera->v4l2);
	if (ret) {
		kfree(camera);
		return ret;
	}
	v4l2_subdev_init(&camera->sd, &hisp120_camera_ops);
	strscpy(camera->sd.name, "hisp120", sizeof(camera->sd.name));
	camera->sd.owner = THIS_MODULE;
	camera->sd.dev = dev;
	camera->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	camera->sd.entity.function = MEDIA_ENT_F_PROC_VIDEO_ISP;
	camera->sd.internal_ops = &hisp120_camera_internal_ops;
	ret = v4l2_device_register_subdev(&camera->v4l2, &camera->sd);
	if (!ret)
		ret = v4l2_device_register_subdev_nodes(&camera->v4l2);
	if (ret) {
		v4l2_device_unregister(&camera->v4l2);
		v4l2_device_put(&camera->v4l2);
		return ret;
	}
	isp->camera = camera;
	return 0;
}

static int kirin710_isp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct kirin710_isp *isp;
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;
	isp = devm_kzalloc(dev, sizeof(*isp), GFP_KERNEL);
	if (!isp)
		return -ENOMEM;
	ret = of_property_read_u32_array(dev->of_node, "clock-value", isp->active_hz,
					 ARRAY_SIZE(isp->active_hz));
	if (ret)
		return ret;
	ret = of_property_read_u32_array(dev->of_node, "clkdis-dvfs", isp->idle_hz,
					 ARRAY_SIZE(isp->idle_hz));
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(isp->clks); i++) {
		long rate;

		if (of_property_match_string(dev->of_node, "clock-names", isp_clk_names[i]) != i)
			return -EINVAL;
		isp->clks[i] = devm_clk_get(dev, isp_clk_names[i]);
		if (IS_ERR(isp->clks[i]))
			return dev_err_probe(dev, PTR_ERR(isp->clks[i]), "getting %s\n", isp_clk_names[i]);
		rate = clk_round_rate(isp->clks[i], isp->active_hz[i]);
		if (rate <= 0)
			return dev_err_probe(dev, rate ?: -EINVAL, "selecting %s rate\n", isp_clk_names[i]);
		dev_dbg(dev, "%s requested %u Hz, rounded %ld Hz\n", isp_clk_names[i],
			isp->active_hz[i], rate);
	}
	isp->clockdep = devm_regulator_get_optional(dev, "isp-clockdep");
	if (IS_ERR(isp->clockdep))
		return dev_err_probe(dev, PTR_ERR(isp->clockdep), "getting ISP clock supply\n");
	isp->core = devm_regulator_get_optional(dev, "isp-core");
	if (IS_ERR(isp->core))
		return dev_err_probe(dev, PTR_ERR(isp->core), "getting ISP core supply\n");
	platform_set_drvdata(pdev, isp);
	ret = hisp120_load_boot_image(dev);
	if (ret)
		return dev_err_probe(dev, ret, "reading ISP firmware from UFS\n");
	spin_lock_init(&isp->link_lock);
	ret = hisp120_get_pins(dev, isp);
	if (ret)
		return dev_err_probe(dev, ret, "getting board camera pins\n");
	ret = kirin710_isp_get_bus(pdev, isp);
	if (ret)
		return ret;
	pm_runtime_enable(dev);
	ret = hisp120_register_camera(dev, isp);
	if (ret)
		pm_runtime_disable(dev);
	return ret;
}

static void kirin710_isp_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct kirin710_isp *isp = dev_get_drvdata(dev);
	struct hisp120_camera *camera = isp->camera;

	mutex_lock(&camera->lock);
	if (isp->firmware)
		hisp120_stop_session(dev);
	camera->dev = NULL;
	mutex_unlock(&camera->lock);
	v4l2_device_unregister(&camera->v4l2);
	v4l2_device_put(&camera->v4l2);
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev) && kirin710_isp_suspend(dev))
		dev_err(dev, "failed to suspend ISP during removal\n");
}

static void kirin710_isp_coredump(struct device *dev)
{
	struct kirin710_isp *isp = dev_get_drvdata(dev);

	mutex_lock(&isp->camera->lock);
	if (isp->link)
		isp->dump_rdr = true;
	mutex_unlock(&isp->camera->lock);
}

static const struct of_device_id kirin710_isp_ids[] = {
	{ .compatible = "hisilicon,isp" },
	{}
};
MODULE_DEVICE_TABLE(of, kirin710_isp_ids);

static struct platform_driver kirin710_isp_driver = {
	.probe = kirin710_isp_probe,
	.remove = kirin710_isp_remove,
	.driver = {
		.name = "kirin710-isp",
		.of_match_table = kirin710_isp_ids,
		.pm = &kirin710_isp_pm,
		.coredump = kirin710_isp_coredump,
	},
};
static int __init kirin710_isp_init(void)
{
	int ret = hisp120_register_rpmsg_driver();

	if (ret)
		return ret;
	ret = platform_driver_register(&kirin710_isp_driver);
	if (ret)
		hisp120_unregister_rpmsg_driver();
	return ret;
}
module_init(kirin710_isp_init);

static void __exit kirin710_isp_exit(void)
{
	platform_driver_unregister(&kirin710_isp_driver);
	hisp120_unregister_rpmsg_driver();
}
module_exit(kirin710_isp_exit);

MODULE_DESCRIPTION("Kirin 710 image signal processor");
MODULE_LICENSE("GPL");
