#include <linux/blkdev.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <adrv.h>
#include <bsp_blk.h>

static struct file *modem_nv_open(const char *name, int flags)
{
	static const char * const partitions[] = {
		PARTITION_MODEM_NVDLOAD_NAME, PARTITION_MODEM_NVDLOAD_CUST_NAME,
		PARTITION_MODEM_NVDEFAULT_NAME, PARTITION_MODEM_NVBACKUP_NAME,
		PARTITION_MODEM_NVSYS_NAME, PARTITION_MODEM_NVIMG_NAME,
	};
	char path[64];
	struct file *file;
	int index;

	if (!name)
		return ERR_PTR(-EINVAL);
	index = match_string(partitions, ARRAY_SIZE(partitions), name);
	if (index < 0)
		return ERR_PTR(-ENOENT);
	snprintf(path, sizeof(path), "/dev/block/by-name/%s", partitions[index]);
	file = filp_open(path, flags, 0);
	if (!IS_ERR(file) && !S_ISBLK(file_inode(file)->i_mode)) {
		filp_close(file, NULL);
		return ERR_PTR(-ENOTBLK);
	}
	return file;
}

int bsp_blk_size(const char *name, u32 *size)
{
	struct file *file;
	loff_t bytes;

	if (!size)
		return -EINVAL;
	file = modem_nv_open(name, O_RDONLY);
	if (IS_ERR(file))
		return PTR_ERR(file);
	bytes = bdev_nr_bytes(file_bdev(file));
	filp_close(file, NULL);
	if (bytes > U32_MAX)
		return -EOVERFLOW;
	*size = bytes;
	return 0;
}

static int modem_nv_transfer(const char *name, loff_t offset, void *data,
			     size_t length, bool write)
{
	struct file *file;
	loff_t bytes;
	ssize_t ret;

	if (!data || offset < 0)
		return -EINVAL;
	file = modem_nv_open(name, write ? O_WRONLY | O_DSYNC : O_RDONLY);
	if (IS_ERR(file))
		return PTR_ERR(file);
	bytes = bdev_nr_bytes(file_bdev(file));
	if (offset > bytes || length > bytes - offset) {
		ret = -EINVAL;
		goto out;
	}
	if (write)
		ret = kernel_write(file, data, length, &offset);
	else
		ret = kernel_read(file, data, length, &offset);
	if (ret >= 0) {
		if (ret != length)
			ret = -EIO;
		else
			ret = write ? vfs_fsync(file, 0) : 0;
	}
out:
	filp_close(file, NULL);
	return ret;
}

int bsp_blk_read(const char *name, loff_t offset, void *data, size_t length)
{
	return modem_nv_transfer(name, offset, data, length, false);
}

int bsp_blk_write(const char *name, loff_t offset, void *data, size_t length)
{
	return modem_nv_transfer(name, offset, data, length, true);
}

int bsp_blk_erase(const char *partition_name)
{
	return 0;
}

EXPORT_SYMBOL(bsp_blk_size);
EXPORT_SYMBOL(bsp_blk_read);
EXPORT_SYMBOL(bsp_blk_write);
EXPORT_SYMBOL(bsp_blk_erase);

