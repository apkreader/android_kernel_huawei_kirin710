/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_KIRIN710_ISP_H
#define _UAPI_LINUX_KIRIN710_ISP_H

#include <linux/types.h>
#include <linux/videodev2.h>

/* The returned ISP address is valid until the last subdevice handle closes. */
struct kirin710_isp_calibration {
	__aligned_u64 data;
	__u32 length;
	__u32 isp_addr;
	__u32 pool_addr;
	__u32 pool_size;
};

#define KIRIN710_ISP_SET_CALIBRATION \
	_IOWR('V', BASE_VIDIOC_PRIVATE, struct kirin710_isp_calibration)

/* Buffer addresses are relative to pool_addr returned at session setup. */
#define KIRIN710_ISP_OUTPUT_OFFSET	(112U << 20)
#define KIRIN710_ISP_OUTPUT_SIZE		(14U << 20)

struct kirin710_isp_output {
	__aligned_u64 data;
	__u32 offset; /* Offset within the output window. */
	__u32 length;
};

/* Read an output buffer after its completion message from the camera ISP. */
#define KIRIN710_ISP_READ_OUTPUT \
	_IOW('V', BASE_VIDIOC_PRIVATE + 1, struct kirin710_isp_output)

/* Hold the matching board sensor powered until the ISP session closes. */
struct kirin710_isp_sensor {
	char model[32];
};
#define KIRIN710_ISP_SELECT_SENSOR \
	_IOW('V', BASE_VIDIOC_PRIVATE + 2, struct kirin710_isp_sensor)

#endif
