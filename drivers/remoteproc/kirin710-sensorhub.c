// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 apkreader
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/compat.h>
#include <linux/kfifo.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/io.h>
#include <linux/iio/iio.h>
#include <linux/iio/buffer.h>
#include <linux/iio/kfifo_buf.h>
#include <linux/jiffies.h>
#include <linux/mailbox/kirin710.h>
#include <linux/mailbox_client.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define HUB_TX_CHANNEL			200
#define HUB_RX_CHANNEL			201
#define HUB_MAILBOX_WORDS		8
#define HUB_MAX_COMMAND_BYTES		128
#define HUB_CONTINUATION		0xff
#define HUB_STARTUP			0x00070001

/* Offsets in the Kirin 710 firmware's CONFIG_ON_DDR structure. */
#define HUB_CONFIG_SIZE			296
#define HUB_CONFIG_LOG_LEVEL		224
#define HUB_CONFIG_COUNTER		256
#define HUB_CONFIG_BOOTTIME		264
#define HUB_LOG_INFO			3

#define HUB_COUNTER_LOW			0x1008
#define HUB_COUNTER_HIGH		0x100c

#define HUB_TAG_SYS			0x89
#define HUB_CMD_STATUS			0x2b
#define HUB_CMD_DYNLOAD			0x2d
#define HUB_STATUS_MIN_READY		2
#define HUB_STATUS_READY		4
#define HUB_TAG_I2C			0x83
#define HUB_CMD_I2C_TRANS		0x29
#define HUB_TAG_ACCEL			1
#define HUB_TAG_GYRO			2
#define HUB_TAG_MAG			3
#define HUB_TAG_ALS			4
#define HUB_TAG_PS			5
#define HUB_CMD_OPEN			1
#define HUB_CMD_CLOSE			3
#define HUB_CMD_INTERVAL		5
#define HUB_CMD_CONFIG			7
#define HUB_CMD_DATA			0x1f
#define HUB_TAG_SHMEM			0x8e
#define HUB_CMD_SHMEM_RECV		0x3b
/* Stock DDR layout: DTS (8 KiB), thermal (7 KiB), load monitor (4 KiB),
 * then two equal-sized receive and transmit areas.
 */
#define HUB_SHMEM_START			0x4c00
#define HUB_SHMEM_RX_SIZE		((SZ_256K - HUB_SHMEM_START) / 2)

struct kirin710_sensorhub {
	struct mbox_client client;
	struct completion ready;
	struct completion reply;
	struct completion firmware_ready;
	struct completion sample_ready;
	struct mutex sample_lock;
	bool sampling, partial_sample;
	u8 sample_tag;
	struct iio_dev *streams[HUB_TAG_PS + 1];
	unsigned long streaming;
	unsigned long android_enabled;
	unsigned long detected;
	struct kirin710_android *android;
	u16 list_id[HUB_TAG_PS + 1];
	u8 fragment_tag;
	u8 fragment_length;
	s32 fragment_xy[2];
	u8 next_fragment;
	s32 xyz[3];
	void __iomem *rx_memory;
	struct work_struct detect;
	struct mbox_chan *tx;
	struct mutex tx_lock;
	spinlock_t lock;
	u16 transaction;
	u8 sequence;
	u16 expected_reply;
	bool pending;
	bool detect_on_ready;
	int result;
	u32 startup[HUB_MAILBOX_WORDS];
	u32 request[HUB_MAILBOX_WORDS];
};

/* Serialize the whole exchange. Continuations have a two-byte header. */
static int kirin710_sensorhub_transfer(struct kirin710_sensorhub *hub, u8 tag,
				      u8 cmd, const void *payload, size_t length,
				      bool reply)
{
	unsigned long flags;
	u32 *msg = hub->request;
	const u8 *next = payload;
	size_t sent, chunk;
	u16 id;
	int ret;

	if (length > HUB_MAX_COMMAND_BYTES - 8)
		return -EMSGSIZE;
	mutex_lock(&hub->tx_lock);
	spin_lock_irqsave(&hub->lock, flags);
	id = ++hub->transaction;
	hub->expected_reply = tag | ((cmd + 1) << 8);
	hub->pending = reply;
	hub->result = -ETIMEDOUT;
	reinit_completion(&hub->reply);
	spin_unlock_irqrestore(&hub->lock, flags);

	msg[0] = tag | (cmd << 8) | (reply ? BIT(16) : 0) |
		 ((u32)hub->sequence++ << 24);
	msg[1] = id | (length << 16);
	memset(msg + 2, 0, sizeof(hub->request) - 8);
	sent = min(length, sizeof(hub->request) - 8);
	if (sent)
		memcpy(msg + 2, next, sent);
	ret = mbox_send_message(hub->tx, msg);
	while (ret >= 0 && sent < length) {
		memset(msg, 0, sizeof(hub->request));
		msg[0] = HUB_CONTINUATION | (hub->sequence++ << 8);
		chunk = min(length - sent, sizeof(hub->request) - 2);
		memcpy((u8 *)msg + 2, next + sent, chunk);
		ret = mbox_send_message(hub->tx, msg);
		sent += chunk;
	}
	if (ret >= 0 && reply)
		wait_for_completion_timeout(&hub->reply, msecs_to_jiffies(2000));

	spin_lock_irqsave(&hub->lock, flags);
	hub->pending = false;
	if (ret >= 0)
		ret = reply ? hub->result : 0;
	spin_unlock_irqrestore(&hub->lock, flags);
	mutex_unlock(&hub->tx_lock);
	return ret;
}

static int kirin710_sensorhub_command(struct kirin710_sensorhub *hub, u8 tag,
				     u8 cmd, const void *payload, size_t length)
{
	return kirin710_sensorhub_transfer(hub, tag, cmd, payload, length, true);
}

static int kirin710_accel_read(struct iio_dev *indio, const struct iio_chan_spec *chan,
			      int *val, int *val2, long mask)
{
	struct kirin710_sensorhub *hub = iio_device_get_drvdata(indio);
	u8 tag = chan->channel;
	const u32 interval[] = { tag == HUB_TAG_ALS ? 350 : tag == HUB_TAG_PS ? 80 : 20, 1, 0 };
	unsigned long flags;
	int ret, close;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;
	ret = iio_device_claim_direct_mode(indio);
	if (ret)
		return ret;
	mutex_lock(&hub->sample_lock);
	if (test_bit(tag, &hub->android_enabled)) {
		ret = -EBUSY;
		goto out;
	}
	ret = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_OPEN, NULL, 0, false);
	if (ret)
		goto out;
	spin_lock_irqsave(&hub->lock, flags);
	reinit_completion(&hub->sample_ready);
	hub->sampling = true;
	hub->sample_tag = tag;
	hub->partial_sample = false;
	spin_unlock_irqrestore(&hub->lock, flags);
	ret = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_INTERVAL,
					 interval, sizeof(interval), false);
	if (!ret && !wait_for_completion_timeout(&hub->sample_ready, msecs_to_jiffies(1500)))
		ret = -ETIMEDOUT;
	spin_lock_irqsave(&hub->lock, flags);
	hub->sampling = false;
	if (!ret)
		*val = hub->xyz[chan->address];
	spin_unlock_irqrestore(&hub->lock, flags);
	close = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_CLOSE, NULL, 0, false);
	if (!ret)
		ret = close ?: IIO_VAL_INT;
out:
	mutex_unlock(&hub->sample_lock);
	iio_device_release_direct_mode(indio);
	return ret;
}

#define HUB_SCAN(index) .scan_index = index, \
	.scan_type = { .sign = 's', .realbits = 32, .storagebits = 32, .endianness = IIO_CPU }
#define HUB_AXIS(tag, kind, axis, index) { .type = kind, .channel = tag, .modified = 1, \
	.channel2 = IIO_MOD_##axis, .address = index, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	HUB_SCAN(index) }

static const struct iio_chan_spec kirin710_accel_channels[] = {
	HUB_AXIS(HUB_TAG_ACCEL, IIO_ACCEL, X, 0), HUB_AXIS(HUB_TAG_ACCEL, IIO_ACCEL, Y, 1),
	HUB_AXIS(HUB_TAG_ACCEL, IIO_ACCEL, Z, 2),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec kirin710_gyro_channels[] = {
	HUB_AXIS(HUB_TAG_GYRO, IIO_ANGL_VEL, X, 0), HUB_AXIS(HUB_TAG_GYRO, IIO_ANGL_VEL, Y, 1),
	HUB_AXIS(HUB_TAG_GYRO, IIO_ANGL_VEL, Z, 2),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};
static const struct iio_chan_spec kirin710_mag_channels[] = {
	HUB_AXIS(HUB_TAG_MAG, IIO_MAGN, X, 0), HUB_AXIS(HUB_TAG_MAG, IIO_MAGN, Y, 1),
	HUB_AXIS(HUB_TAG_MAG, IIO_MAGN, Z, 2),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};
static const struct iio_chan_spec kirin710_light_channel[] = {
	{ .type = IIO_LIGHT, .channel = HUB_TAG_ALS, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	  HUB_SCAN(0) }, IIO_CHAN_SOFT_TIMESTAMP(1),
};
static const struct iio_chan_spec kirin710_prox_channel[] = {
	{ .type = IIO_PROXIMITY, .channel = HUB_TAG_PS, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	  HUB_SCAN(0) }, IIO_CHAN_SOFT_TIMESTAMP(1),
};

static const struct iio_info kirin710_accel_info = { .read_raw = kirin710_accel_read };

/* Layout of Huawei's g_sensor_platform_data, including its packed I2C header. */
struct kirin710_accel_params {
	u8 bus_type, bus, disable_sample;
	u8 address[4];
	u8 axis[3], negate[3], pin;
	u16 gpio1, gpio2, gpio2_sh, interval;
	s32 offset[3], sensitivity[3];
	u8 device_type, style, way;
	u16 threshold[3];
	u8 wakeup, extra[50];
};
static_assert(sizeof(struct kirin710_accel_params) == 112);

static u32 kirin710_sensor_property(struct device_node *node, const char *name, u32 fallback)
{
	u32 value;

	return of_property_read_u32(node, name, &value) ? fallback : value;
}

/* The firmware uses the stock PL061 bank number, independent of Linux gpiochip bases. */
static u16 kirin710_sensor_gpio(struct device_node *node, const char *name, u16 fallback)
{
	struct of_phandle_args gpio;
	const char *clock;
	unsigned int bank;
	int ret;

	if (of_parse_phandle_with_args(node, name, "#gpio-cells", 0, &gpio))
		return fallback;
	ret = of_property_read_string_index(gpio.np, "clock-names", 0, &clock);
	if (!ret && !strncmp(clock, "pclk_gpio", 9) &&
	    !kstrtouint(clock + 9, 10, &bank) && bank < 256 &&
	    gpio.args_count >= 1 && gpio.args[0] < 8)
		fallback = bank * 8 + gpio.args[0];
	of_node_put(gpio.np);
	return fallback;
}

static int kirin710_buffer_enable(struct iio_dev *indio)
{
	struct kirin710_sensorhub *hub = iio_device_get_drvdata(indio);
	unsigned int tag = indio->channels[0].channel;
	const u32 interval[] = { tag == HUB_TAG_ALS ? 350 : tag == HUB_TAG_PS ? 80 : 20, 1, 0 };
	int ret;

	guard(mutex)(&hub->sample_lock);
	if (test_bit(tag, &hub->android_enabled))
		return -EBUSY;
	ret = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_OPEN, NULL, 0, false);
	if (ret)
		return ret;
	set_bit(tag, &hub->streaming);
	ret = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_INTERVAL,
					 interval, sizeof(interval), false);
	if (ret) {
		clear_bit(tag, &hub->streaming);
		kirin710_sensorhub_transfer(hub, tag, HUB_CMD_CLOSE, NULL, 0, false);
	}
	return ret;
}

static int kirin710_buffer_disable(struct iio_dev *indio)
{
	struct kirin710_sensorhub *hub = iio_device_get_drvdata(indio);
	unsigned int tag = indio->channels[0].channel;
	unsigned long flags;

	guard(mutex)(&hub->sample_lock);
	spin_lock_irqsave(&hub->lock, flags);
	clear_bit(tag, &hub->streaming);
	spin_unlock_irqrestore(&hub->lock, flags);
	return kirin710_sensorhub_transfer(hub, tag, HUB_CMD_CLOSE, NULL, 0, false);
}

static const struct iio_buffer_setup_ops kirin710_buffer_ops = {
	.postenable = kirin710_buffer_enable,
	.predisable = kirin710_buffer_disable,
};

static int kirin710_register_iio(struct kirin710_sensorhub *hub, const char *name,
				 const struct iio_chan_spec *channels, unsigned int count)
{
	struct iio_dev *indio = devm_iio_device_alloc(hub->client.dev, 0);
	static const unsigned long vector_mask[] = { 7, 0 }, scalar_mask[] = { 1, 0 };
	int ret;

	if (!indio)
		return -ENOMEM;
	iio_device_set_drvdata(indio, hub);
	indio->name = name;
	indio->info = &kirin710_accel_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = channels;
	indio->num_channels = count;
	indio->available_scan_masks = count == 4 ? vector_mask : scalar_mask;
	ret = devm_iio_kfifo_buffer_setup(hub->client.dev, indio, &kirin710_buffer_ops);
	if (ret)
		return ret;
	hub->streams[channels[0].channel] = indio;
	return devm_iio_device_register(hub->client.dev, indio);
}

static int kirin710_register_accel(struct kirin710_sensorhub *hub, struct device_node *node)
{
	struct {
		u32 subcmd;
		struct kirin710_accel_params params;
	} config = { .subcmd = 2 };
	struct kirin710_accel_params *p = &config.params;
	int ret;

	p->bus_type = HUB_TAG_I2C;
	p->bus = kirin710_sensor_property(node, "bus_number", 0);
	put_unaligned_le32(kirin710_sensor_property(node, "reg", 0), p->address);
	p->axis[0] = kirin710_sensor_property(node, "axis_map_x", 1);
	p->axis[1] = kirin710_sensor_property(node, "axis_map_y", 0);
	p->axis[2] = kirin710_sensor_property(node, "axis_map_z", 2);
	p->negate[0] = kirin710_sensor_property(node, "negate_x", 0);
	p->negate[1] = kirin710_sensor_property(node, "negate_y", 1);
	p->negate[2] = kirin710_sensor_property(node, "negate_z", 0);
	p->pin = kirin710_sensor_property(node, "used_int_pin", 2);
	p->gpio1 = kirin710_sensor_gpio(node, "gpio_int1", 208);
	p->gpio2 = kirin710_sensor_gpio(node, "gpio_int2", 0);
	p->gpio2_sh = kirin710_sensor_property(node, "gpio_int2_sh", 0);
	p->interval = kirin710_sensor_property(node, "poll_interval", 10);
	p->device_type = kirin710_sensor_property(node, "device_type", 0);
	p->style = kirin710_sensor_property(node, "calibrate_style", 0);
	p->way = kirin710_sensor_property(node, "calibrate_way", 0);
	p->threshold[0] = kirin710_sensor_property(node, "x_calibrate_thredhold", 250);
	p->threshold[1] = kirin710_sensor_property(node, "y_calibrate_thredhold", 250);
	p->threshold[2] = kirin710_sensor_property(node, "z_calibrate_thredhold", 320);
	p->wakeup = kirin710_sensor_property(node, "wakeup_duration", 0x60);

	ret = kirin710_sensorhub_command(hub, HUB_TAG_ACCEL, HUB_CMD_CONFIG, &config, sizeof(config));
	if (ret)
		return ret;
	return kirin710_register_iio(hub, "kirin710-accelerometer", kirin710_accel_channels,
				     ARRAY_SIZE(kirin710_accel_channels));
}

/* Parameter layouts are the MCU ABI, including its seven-byte bus header. */
struct hub_bus {
	u8 type, number, disable_sample, addr[4];
};

struct hub_gyro_params {
	struct hub_bus bus;
	u8 exist, position, axis[3], negate[3];
	u16 gpio1, gpio2, gpio2_sh, interval;
	u8 fix_y, still, way;
	u16 threshold, range;
	u8 extra[50];
};

struct hub_mag_params {
	struct hub_bus bus;
	u8 axis[3], negate[3], outbit, method;
	u16 drdy, reset;
	u8 filter, charger, pdc[27];
	u16 interval;
	u8 extra[50];
};

struct hub_light_params {
	struct hub_bus bus;
	u16 gpio;
	u8 atime, gain;
	u16 interval, init;
	s16 threshold, ga1, ga2, ga3, b, c, d;
	u8 phone, version, dynamic, color, extra[66], backlight, always_open;
};

struct hub_prox_params {
	struct hub_bus bus;
	u8 pulses;
	u16 gpio;
	u8 persistent, ptime, on, oily;
	u16 interval, init, oily_judge;
	s32 minimum, window, wave, threshold, sun;
	u16 cal20, cal5, cal3;
	u8 wtime, pulse_len, gain, current_ma, limited, pd, avg, offset_max, offset_min;
	u16 oily_max, oily_add;
	u8 loops, count;
	u16 tp_threshold;
	u8 extra[50];
};

static void kirin710_axes(struct device_node *node, u8 axis[3], u8 negate[3])
{
	static const char * const map[] = { "axis_map_x", "axis_map_y", "axis_map_z" };
	static const char * const sign[] = { "negate_x", "negate_y", "negate_z" };
	int i;

	for (i = 0; i < 3; i++) {
		axis[i] = kirin710_sensor_property(node, map[i], i);
		negate[i] = kirin710_sensor_property(node, sign[i], 0);
	}
}

static int kirin710_register_sensor(struct kirin710_sensorhub *hub, struct device_node *node,
				    unsigned int tag)
{
	struct {
		u32 subcmd;
		union {
			struct hub_gyro_params gyro;
			struct hub_mag_params mag;
			struct hub_light_params light;
			struct hub_prox_params prox;
		};
	} cfg = { .subcmd = 2 };
	struct hub_bus bus = { .type = HUB_TAG_I2C };
	const struct iio_chan_spec *channels;
	const char *name;
	size_t len;
	unsigned int count;
	int ret;

	if (tag == HUB_TAG_ACCEL)
		return kirin710_register_accel(hub, node);
	bus.number = kirin710_sensor_property(node, "bus_number", 0);
	put_unaligned_le32(kirin710_sensor_property(node, "reg", 0), bus.addr);

	switch (tag) {
	case HUB_TAG_GYRO: {
		struct hub_gyro_params *p = &cfg.gyro;

		p->bus = bus;
		p->position = kirin710_sensor_property(node, "position", 1);
		kirin710_axes(node, p->axis, p->negate);
		p->gpio1 = kirin710_sensor_gpio(node, "gpio_int1", 210);
		p->interval = kirin710_sensor_property(node, "poll_interval", 10);
		p->fix_y = kirin710_sensor_property(node, "fac_fix_offset_Y", 100);
		p->still = kirin710_sensor_property(node, "still_calibrate_threshold", 5);
		p->way = kirin710_sensor_property(node, "calibrate_way", 0);
		p->threshold = kirin710_sensor_property(node, "calibrate_thredhold", 572);
		p->range = kirin710_sensor_property(node, "gyro_range", 2000);
		len = sizeof(*p);
		channels = kirin710_gyro_channels;
		count = ARRAY_SIZE(kirin710_gyro_channels);
		name = "kirin710-gyroscope";
		break;
	}
	case HUB_TAG_MAG: {
		struct hub_mag_params *p = &cfg.mag;
		u32 value;
		unsigned int i;

		p->bus = bus;
		kirin710_axes(node, p->axis, p->negate);
		p->method = kirin710_sensor_property(node, "calibrate_method", 1);
		p->outbit = kirin710_sensor_property(node, "outbit", 0);
		p->reset = kirin710_sensor_gpio(node, "gpio_reset", 0);
		for (i = 0; i < ARRAY_SIZE(p->pdc); i++) {
			if (of_property_read_u32_index(node, "softiron_parameter", i, &value))
				break;
			p->pdc[i] = value;
		}
		p->interval = kirin710_sensor_property(node, "poll_interval", 10);
		len = sizeof(*p);
		channels = kirin710_mag_channels;
		count = ARRAY_SIZE(kirin710_mag_channels);
		name = "kirin710-compass";
		break;
	}
	case HUB_TAG_ALS: {
		struct hub_light_params *p = &cfg.light;
		struct device_node *panel __free(device_node) = of_find_node_by_path("/huawei,lcd_panel");
		const char *model;
		/* Huawei BH1726 transmission coefficients for the MAR VN1 display variants. */
		static const struct {
			const char *prefix;
			s16 coeff[16];
		} panels[] = {
			{ "tm_", {268,273,96,96,163,177,26,26,900,1100,3161,3161,13502,2135,7000,100} },
			{ "jdi_", {163,107,75,75,102,43,20,20,900,1600,3750,3750,20864,2880,7000,100} },
			{ "cmi_", {333,112,58,58,293,53,15,15,900,1500,3866,3866,14587,1957,7000,100} },
			{ "boe_", {208,164,112,112,118,66,29,29,900,1700,3862,3862,16256,2301,7000,100} },
		};
		unsigned int i;

		p->bus = bus;
		p->gpio = kirin710_sensor_gpio(node, "gpio_int1", 206);
		p->atime = kirin710_sensor_property(node, "atime", 0xdb);
		p->gain = kirin710_sensor_property(node, "again", 1);
		p->interval = kirin710_sensor_property(node, "poll_interval", 1000);
		p->init = kirin710_sensor_property(node, "init_time", 150);
		p->threshold = kirin710_sensor_property(node, "threshold_value", 1);
		p->ga1 = kirin710_sensor_property(node, "GA1", 4166);
		p->ga2 = kirin710_sensor_property(node, "GA2", 3000);
		p->ga3 = kirin710_sensor_property(node, "GA3", 3750);
		p->phone = kirin710_sensor_property(node, "als_phone_type", 0);
		p->version = kirin710_sensor_property(node, "als_phone_version", 0);
		if (of_device_is_compatible(node, "huawei,B") && p->phone == 47 && p->version == 12 &&
		    !of_property_read_string(panel, "lcd_panel_type", &model))
			for (i = 0; i < ARRAY_SIZE(panels); i++)
				if (str_has_prefix(model, panels[i].prefix)) {
					memcpy(p->extra, panels[i].coeff, sizeof(panels[i].coeff));
					break;
				}
		p->dynamic = kirin710_sensor_property(node, "als_gain_dynamic", 0);
		p->backlight = kirin710_sensor_property(node, "is_bllevel_supported", 0);
		len = sizeof(*p);
		channels = kirin710_light_channel;
		count = ARRAY_SIZE(kirin710_light_channel);
		name = "kirin710-light";
		break;
	}
	case HUB_TAG_PS: {
		struct hub_prox_params *p = &cfg.prox;

		p->bus = bus;
		p->gpio = kirin710_sensor_gpio(node, "gpio_int1", 206);
		p->pulses = kirin710_sensor_property(node, "ps_pulse_count", 5);
		p->persistent = 0x33;
		p->ptime = 0xff;
		p->oily = kirin710_sensor_property(node, "ps_oily_threshold", 2);
		p->interval = kirin710_sensor_property(node, "poll_interval", 250);
		p->init = 100;
		p->minimum = kirin710_sensor_property(node, "min_proximity_value", 750);
		p->window = kirin710_sensor_property(node, "pwindows_value", 100);
		p->wave = kirin710_sensor_property(node, "pwave_value", 60);
		p->threshold = kirin710_sensor_property(node, "threshold_value", 70);
		p->sun = 5500;
		p->cal20 = kirin710_sensor_property(node, "ps_calib_20cm_threshold", 120);
		p->cal5 = kirin710_sensor_property(node, "ps_calib_5cm_threshold", 200);
		p->cal3 = kirin710_sensor_property(node, "ps_calib_3cm_threshold", 250);
		p->wtime = 100;
		p->pulse_len = kirin710_sensor_property(node, "pulse_len", 8);
		p->gain = kirin710_sensor_property(node, "pgain", 4);
		p->current_ma = kirin710_sensor_property(node, "led_current", 0x40);
		p->limited = 0xc0;
		p->pd = 3;
		p->avg = kirin710_sensor_property(node, "prox_avg", 2);
		p->offset_max = kirin710_sensor_property(node, "offset_max", 200);
		p->offset_min = kirin710_sensor_property(node, "offset_min", 50);
		p->oily_max = kirin710_sensor_property(node, "oily_max_near_pdata", 230);
		p->oily_add = kirin710_sensor_property(node, "max_oily_add_pdata", 50);
		p->loops = kirin710_sensor_property(node, "max_near_pdata_loop", 4);
		p->count = kirin710_sensor_property(node, "oily_count_size", 12);
		len = sizeof(*p);
		channels = kirin710_prox_channel;
		count = ARRAY_SIZE(kirin710_prox_channel);
		name = "kirin710-proximity";
		break;
	}
	default:
		return -EINVAL;
	}
	ret = kirin710_sensorhub_command(hub, tag, HUB_CMD_CONFIG, &cfg, sizeof(cfg.subcmd) + len);
	if (ret)
		return ret;
	return kirin710_register_iio(hub, name, channels, count);
}

struct kirin710_hub_files {
	u8 end, count;
	__le16 ids[11]; /* A single 32-byte mailbox transfer. */
};

static int kirin710_sensorhub_add_file(struct kirin710_hub_files *files, u32 id)
{
	unsigned int i;

	if (id > U16_MAX)
		return -EINVAL;
	for (i = 0; i < files->count; i++) {
		if (le16_to_cpu(files->ids[i]) == id)
			return 0;
		if (le16_to_cpu(files->ids[i]) > id)
			break;
	}
	if (files->count == ARRAY_SIZE(files->ids))
		return -ENOSPC;
	memmove(files->ids + i + 1, files->ids + i, (files->count - i) * sizeof(__le16));
	files->ids[i] = cpu_to_le16(id);
	files->count++;
	return 0;
}

static void kirin710_sensorhub_detect(struct work_struct *work)
{
	static const char * const groups[] = {
		"gsensor", "gyroscope", "compass", "light", "proximity",
	};
	struct kirin710_sensorhub *hub = container_of(work, struct kirin710_sensorhub, detect);
	struct device_node *root __free(device_node) = of_find_node_by_path("/sensorhub");
	struct device_node *config __free(device_node) =
		of_find_compatible_node(NULL, NULL, "huawei,sensorhub");
	struct kirin710_hub_files files = { .end = 1 };
	struct device_node *matched[ARRAY_SIZE(groups)] = {};
	unsigned int i;
	u32 file;
	int count, ret;

	if (!root)
		return;
	for (i = 0; i < ARRAY_SIZE(groups); i++) {
		struct device_node *group __free(device_node) = of_get_child_by_name(root, groups[i]);

		for_each_available_child_of_node_scoped(group, chip) {
			u32 bus, addr, reg, expected;
			int id, n, j;

			n = of_property_count_u32_elems(chip, "chip_id_value");
			if (n <= 0 || of_property_present(chip, "combo_bus_type") ||
			    of_property_read_u32(chip, "bus_number", &bus) || bus > U8_MAX ||
			    of_property_read_u32(chip, "reg", &addr) || addr > 0x7f ||
			    of_property_read_u32(chip, "chip_id_register", &reg) || reg > U8_MAX)
				continue;
			/* bus ID, address, RX/TX lengths, register number */
			u32 request[] = { bus, addr, 1 | (1 << 16), reg };

			id = kirin710_sensorhub_command(hub, HUB_TAG_I2C, HUB_CMD_I2C_TRANS,
						       request, 13);
			if (id == -EREMOTEIO)
				continue;
			if (id < 0) {
				dev_warn(hub->client.dev, "sensor hub transaction for %pOF failed: %d\n",
					 chip, id);
				goto put_nodes;
			}
			for (j = 0; j < n; j++)
				if (!of_property_read_u32_index(chip, "chip_id_value", j, &expected) &&
				    expected == id)
					break;
			if (j < n) {
				dev_info(hub->client.dev, "%pOF reported chip ID %#x\n", chip, id);
				matched[i] = of_node_get(chip);
				if (of_property_read_u32(chip, "file_id", &file) ||
				    kirin710_sensorhub_add_file(&files, file))
					goto put_nodes;
				break;
			}
		}
	}
	count = of_property_count_u32_elems(config, "adapt_file_id");
	if (count < 0)
		goto put_nodes;
	for (i = 0; i < count; i++) {
		if (of_property_read_u32_index(config, "adapt_file_id", i, &file) ||
		    kirin710_sensorhub_add_file(&files, file))
			goto put_nodes;
	}
	ret = kirin710_sensorhub_command(hub, HUB_TAG_SYS, HUB_CMD_DYNLOAD, &files,
					 2 + files.count * sizeof(files.ids[0]));
	if (ret < 0)
		dev_warn(hub->client.dev, "sensor firmware load failed: %d\n", ret);
	else if (wait_for_completion_timeout(&hub->firmware_ready, msecs_to_jiffies(2000)))
		for (i = 0; i < ARRAY_SIZE(groups); i++) {
			if (!matched[i])
				continue;
			ret = kirin710_register_sensor(hub, matched[i], i + HUB_TAG_ACCEL);
			if (ret)
				dev_warn(hub->client.dev, "%pOF setup failed: %d\n", matched[i], ret);
			else {
				WRITE_ONCE(hub->list_id[i + HUB_TAG_ACCEL],
					   kirin710_sensor_property(matched[i], "sensor_list_info_id", 0));
				set_bit(i + HUB_TAG_ACCEL, &hub->detected);
			}
		}
put_nodes:
	for (i = 0; i < ARRAY_SIZE(matched); i++)
		of_node_put(matched[i]);
}

/* The shipped Huawei sensor service reads one timestamped record per read(2).
 * Its five physical sensor type numbers match the five firmware tags.
 */
struct kirin710_event {
	s64 timestamp;
	u16 tag, length;
	s32 data[16];
};

struct kirin710_android {
	struct miscdevice misc;
	struct platform_device *platform;
	struct kirin710_sensorhub *hub;
	struct kref refs;
	struct mutex control;
	spinlock_t queue_lock;
	wait_queue_head_t wait;
	DECLARE_KFIFO(events, struct kirin710_event, 128);
};

struct kirin710_reader {
	struct kirin710_android *android;
	unsigned long enabled;
};

static bool kirin710_queue_event(struct kirin710_android *android, u16 tag,
				 const void *data, u16 length)
{
	struct kirin710_event event = { .timestamp = tag ? ktime_get_boottime_ns() : 0,
					.tag = tag, .length = length };
	unsigned long flags;
	bool queued;

	if (!length || length > sizeof(event.data))
		return false;
	memcpy(event.data, data, length);
	spin_lock_irqsave(&android->queue_lock, flags);
	queued = kfifo_put(&android->events, event);
	spin_unlock_irqrestore(&android->queue_lock, flags);
	if (queued)
		wake_up_interruptible(&android->wait);
	return queued;
}

static void kirin710_android_free(struct kref *ref)
{
	kfree(container_of(ref, struct kirin710_android, refs));
}

static int kirin710_android_open(struct inode *inode, struct file *file)
{
	struct kirin710_android *android = container_of(file->private_data, struct kirin710_android, misc);
	struct kirin710_reader *reader = kzalloc(sizeof(*reader), GFP_KERNEL);

	if (!reader)
		return -ENOMEM;
	kref_get(&android->refs);
	reader->android = android;
	file->private_data = reader;
	return 0;
}

static ssize_t kirin710_android_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct kirin710_android *android = ((struct kirin710_reader *)file->private_data)->android;
	struct kirin710_event event;
	unsigned long flags;
	size_t size;
	int ret;

	for (;;) {
		spin_lock_irqsave(&android->queue_lock, flags);
		if (kfifo_peek(&android->events, &event)) {
			size = offsetof(struct kirin710_event, data) + event.length;
			if (count >= size)
				kfifo_skip(&android->events);
			spin_unlock_irqrestore(&android->queue_lock, flags);
			if (count < size)
				return -EMSGSIZE;
			return copy_to_user(buf, &event, size) ? -EFAULT : (ssize_t)size;
		}
		spin_unlock_irqrestore(&android->queue_lock, flags);
		if (!READ_ONCE(android->hub))
			return -ENODEV;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(android->wait, !kfifo_is_empty(&android->events) ||
					       !READ_ONCE(android->hub));
		if (ret)
			return ret;
	}
}

static __poll_t kirin710_android_poll(struct file *file, poll_table *wait)
{
	struct kirin710_android *android = ((struct kirin710_reader *)file->private_data)->android;

	poll_wait(file, &android->wait, wait);
	if (!READ_ONCE(android->hub))
		return EPOLLHUP;
	return kfifo_is_empty(&android->events) ? 0 : EPOLLIN | EPOLLRDNORM;
}

static int kirin710_android_stop(struct kirin710_reader *reader, int tag)
{
	struct kirin710_sensorhub *hub = reader->android->hub;
	int ret;

	if (!test_bit(tag, &reader->enabled))
		return 0;
	ret = kirin710_sensorhub_transfer(hub, tag, HUB_CMD_CLOSE, NULL, 0, false);
	clear_bit(tag, &reader->enabled);
	clear_bit(tag, &hub->android_enabled);
	return ret;
}

static int kirin710_android_release(struct inode *inode, struct file *file)
{
	struct kirin710_reader *reader = file->private_data;
	struct kirin710_android *android = reader->android;
	int tag;

	mutex_lock(&android->control);
	if (android->hub) {
		guard(mutex)(&android->hub->sample_lock);
		for_each_set_bit(tag, &reader->enabled, HUB_TAG_PS + 1)
			kirin710_android_stop(reader, tag);
	}
	mutex_unlock(&android->control);
	kref_put(&android->refs, kirin710_android_free);
	kfree(reader);
	return 0;
}

static long kirin710_android_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct kirin710_reader *reader = file->private_data;
	struct kirin710_android *android = reader->android;
	struct { s32 tag, period_ms, timeout_ms, flags; } param;
	struct kirin710_sensorhub *hub;
	void __user *user = (void __user *)arg;
	u32 interval[3] = { 0, 1, 0 };
	int ret;

	guard(mutex)(&android->control);
	hub = android->hub;
	if (!hub)
		return -ENODEV;
	if (cmd == _IOR(0xb1, 0x51, short))
		return put_user(1, (int __user *)user);
	if (copy_from_user(&param, user, sizeof(param)))
		return -EFAULT;
	if (param.tag < HUB_TAG_ACCEL || param.tag > HUB_TAG_PS ||
	    !test_bit(param.tag, &hub->detected))
		return -EINVAL;
	guard(mutex)(&hub->sample_lock);
	switch (cmd) {
	case _IOW(0xb1, 1, short): /* Stock starts on the first DELAY or BATCH. */
		return 0;
	case _IOW(0xb1, 2, short):
		return kirin710_android_stop(reader, param.tag);
	case _IOR(0xb1, 5, short):
		return kirin710_queue_event(android, 0, &param.tag, sizeof(param.tag)) ? 0 : -ENOSPC;
	case _IOW(0xb1, 3, short):
	case _IOR(0xb1, 4, short):
		break;
	default:
		return -ENOTTY;
	}
	if (test_bit(param.tag, &hub->streaming))
		return -EBUSY;
	if (!test_bit(param.tag, &reader->enabled)) {
		if (test_bit(param.tag, &hub->android_enabled))
			return -EBUSY;
		ret = kirin710_sensorhub_transfer(hub, param.tag, HUB_CMD_OPEN, NULL, 0, false);
		if (ret)
			return ret;
		set_bit(param.tag, &reader->enabled);
		set_bit(param.tag, &hub->android_enabled);
	}
	interval[0] = clamp_t(s32, param.period_ms, 4, 1000);
	ret = kirin710_sensorhub_transfer(hub, param.tag, HUB_CMD_INTERVAL, interval,
					 sizeof(interval), false);
	if (ret)
		kirin710_android_stop(reader, param.tag);
	return ret;
}

static const struct file_operations kirin710_android_fops = {
	.owner = THIS_MODULE,
	.open = kirin710_android_open,
	.read = kirin710_android_read,
	.poll = kirin710_android_poll,
	.release = kirin710_android_release,
	.unlocked_ioctl = kirin710_android_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static ssize_t sensor_list_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct kirin710_sensorhub *hub = dev_get_drvdata(dev);
	u16 ids[HUB_TAG_PS + 1] = {};
	unsigned int tag, count = 0;

	for (tag = HUB_TAG_ACCEL; tag <= HUB_TAG_PS; tag++)
		if (test_bit(tag, &hub->detected))
			ids[++count] = READ_ONCE(hub->list_id[tag]);
	ids[0] = count;
	memcpy(buf, ids, (count + 1) * sizeof(u16));
	return (count + 1) * sizeof(u16);
}
static DEVICE_ATTR_RO(sensor_list_info);

static ssize_t hifi_supported_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(hifi_supported);

/* Version 15 tells Huawei's HAL that acceleration is reported in micro-g. */
static ssize_t libsensor_ver_show(const struct class *class,
				  const struct class_attribute *attr, char *buf)
{
	put_unaligned_le32(15, buf);
	return sizeof(u32);
}
static CLASS_ATTR_RO(libsensor_ver);

static struct attribute *kirin710_class_attrs[] = {
	&class_attr_libsensor_ver.attr, NULL,
};
ATTRIBUTE_GROUPS(kirin710_class);

static const struct class kirin710_sensor_class = {
	.name = "sensors",
	.class_groups = kirin710_class_groups,
};

static struct attribute *kirin710_android_attrs[] = {
	&dev_attr_sensor_list_info.attr, &dev_attr_hifi_supported.attr, NULL,
};
ATTRIBUTE_GROUPS(kirin710_android);

static void kirin710_android_detach(void *data)
{
	struct kirin710_android *android = data;
	struct kirin710_sensorhub *hub = android->hub;

	misc_deregister(&android->misc);
	platform_device_unregister(android->platform);
	class_unregister(&kirin710_sensor_class);
	mutex_lock(&android->control);
	spin_lock_irq(&hub->lock);
	hub->android = NULL;
	WRITE_ONCE(android->hub, NULL);
	spin_unlock_irq(&hub->lock);
	mutex_unlock(&android->control);
	wake_up_interruptible(&android->wait);
	kref_put(&android->refs, kirin710_android_free);
}

static int kirin710_android_register(struct kirin710_sensorhub *hub)
{
	struct kirin710_android *android = kzalloc(sizeof(*android), GFP_KERNEL);
	int ret;

	if (!android)
		return -ENOMEM;
	kref_init(&android->refs);
	android->hub = hub;
	mutex_init(&android->control);
	spin_lock_init(&android->queue_lock);
	init_waitqueue_head(&android->wait);
	INIT_KFIFO(android->events);
	android->misc.minor = MISC_DYNAMIC_MINOR;
	android->misc.name = "sensorhub";
	android->misc.fops = &kirin710_android_fops;
	android->platform = platform_device_alloc("huawei_sensor", PLATFORM_DEVID_NONE);
	if (!android->platform) {
		ret = -ENOMEM;
		goto free_android;
	}
	platform_set_drvdata(android->platform, hub);
	android->platform->dev.groups = kirin710_android_groups;
	ret = class_register(&kirin710_sensor_class);
	if (ret) {
		platform_device_put(android->platform);
		goto free_android;
	}
	ret = platform_device_add(android->platform);
	if (ret) {
		platform_device_put(android->platform);
		class_unregister(&kirin710_sensor_class);
		goto free_android;
	}
	ret = misc_register(&android->misc);
	if (ret) {
		platform_device_unregister(android->platform);
		class_unregister(&kirin710_sensor_class);
		goto free_android;
	}
	spin_lock_irq(&hub->lock);
	hub->android = android;
	spin_unlock_irq(&hub->lock);
	return devm_add_action_or_reset(hub->client.dev, kirin710_android_detach, android);
free_android:
	kfree(android);
	return ret;
}

static void kirin710_report_sample(struct kirin710_sensorhub *hub, unsigned int tag,
				   s32 x, s32 y, s32 z)
{
	struct {
		s32 xyz[3];
		s64 timestamp __aligned(8);
	} scan = { .xyz = { x, y, z } };

	if (test_bit(tag, &hub->streaming)) {
		struct iio_dev *indio = hub->streams[tag];

		if (tag >= HUB_TAG_ALS)
			scan.xyz[1] = scan.xyz[2] = 0;
		iio_push_to_buffers_with_timestamp(indio, &scan, iio_get_time_ns(indio));
	}
	if (hub->sampling && hub->sample_tag == tag) {
		memcpy(hub->xyz, scan.xyz, sizeof(hub->xyz));
		hub->sampling = false;
		complete(&hub->sample_ready);
	}
}

static void kirin710_sensorhub_shared_sample(struct kirin710_sensorhub *hub, const u32 *words)
{
	u32 length = words[3], offset = words[4], checksum = 0;
	unsigned int tag = words[2];
	u8 packet[128];
	s32 xyz[3] = {};
	unsigned int i;

	/* A short shared-memory report has an additive checksum and needs no ACK. */
	if (tag < HUB_TAG_ACCEL || tag > HUB_TAG_PS || words[5] != 1 ||
	    length < (tag < HUB_TAG_ALS ? 36 : 28) ||
	    length > sizeof(packet) || offset > HUB_SHMEM_RX_SIZE - length)
		return;
	memcpy_fromio(packet, hub->rx_memory + offset, length);
	for (i = 0; i < length; i++)
		checksum += packet[i];
	if (checksum != words[6] || packet[0] != tag || packet[1] != HUB_CMD_DATA ||
	    get_unaligned_le16(packet + 6) != length - 8 ||
	    get_unaligned_le16(packet + 10) != 1 ||
	    get_unaligned_le16(packet + 12) != length - 24)
		return;
	for (i = 0; i < min_t(u32, ARRAY_SIZE(xyz), (length - 24) / 4); i++)
		xyz[i] = get_unaligned_le32(packet + 24 + i * sizeof(u32));
	if (hub->android && test_bit(tag, &hub->android_enabled))
		kirin710_queue_event(hub->android, tag, packet + 24, length - 24);
	kirin710_report_sample(hub, tag, xyz[0], xyz[1], xyz[2]);
}

static void kirin710_sensorhub_receive(struct mbox_client *client, void *data)
{
	struct kirin710_sensorhub *hub = container_of(client, struct kirin710_sensorhub, client);
	const u32 *words = data;
	u8 tag = words[0];
	unsigned long flags;
	u16 status;

	/* A single XYZ sample spans one header frame and one continuation. */
	spin_lock_irqsave(&hub->lock, flags);
	if ((u16)words[0] == (HUB_TAG_SHMEM | (HUB_CMD_SHMEM_RECV << 8)) &&
	    (words[1] >> 16) == 24)
		kirin710_sensorhub_shared_sample(hub, words);
	if (tag == HUB_CONTINUATION && hub->partial_sample &&
	    (u8)(words[0] >> 8) == hub->next_fragment) {
		s32 values[4] = { hub->fragment_xy[0], hub->fragment_xy[1],
				  get_unaligned_le32((const u8 *)data + 2),
				  get_unaligned_le32((const u8 *)data + 6) };

		if (hub->android && test_bit(hub->fragment_tag, &hub->android_enabled))
			kirin710_queue_event(hub->android, hub->fragment_tag, values, hub->fragment_length);
		kirin710_report_sample(hub, hub->fragment_tag, hub->fragment_xy[0],
				      hub->fragment_xy[1], get_unaligned_le32((const u8 *)data + 2));
	}
	hub->partial_sample = false;
	if (tag >= HUB_TAG_ACCEL && tag <= HUB_TAG_PS && (u8)(words[0] >> 8) == HUB_CMD_DATA &&
	    (words[2] >> 16) == 1 &&
	    (words[1] >> 16) == 16 + (u16)words[3]) {
		if (tag >= HUB_TAG_ALS && (u16)words[3] >= 4) {
			if (hub->android && test_bit(tag, &hub->android_enabled))
				kirin710_queue_event(hub->android, tag, &words[6],
						     min_t(u16, words[3], 8));
			kirin710_report_sample(hub, tag, words[6], 0, 0);
		} else if ((u16)words[3] >= 12 && (u16)words[3] <= 16) {
			hub->fragment_xy[0] = words[6];
			hub->fragment_xy[1] = words[7];
			hub->fragment_tag = tag;
			hub->fragment_length = (u16)words[3];
			hub->next_fragment = (words[0] >> 24) + 1;
			hub->partial_sample = true;
		}
	}
	spin_unlock_irqrestore(&hub->lock, flags);
	if ((u8)words[0] == HUB_CONTINUATION)
		return;
	if (!((words[0] >> 8) & 1)) {
		u16 length = words[1] >> 16;

		spin_lock_irqsave(&hub->lock, flags);
		if (hub->pending && (u16)words[0] == hub->expected_reply &&
		    (u16)words[1] == hub->transaction) {
			/* Huawei replies carry errno and a subcommand before the data. */
			hub->result = -EPROTO;
			if (length >= 4 && words[2])
				hub->result = -EREMOTEIO;
			else if ((u8)words[0] == HUB_TAG_I2C && length == 9)
				hub->result = words[4] & 0xff;
			else if ((u8)words[0] != HUB_TAG_I2C && length >= 4 && length <= 24)
				hub->result = 0;
			hub->pending = false;
			complete(&hub->reply);
		}
		spin_unlock_irqrestore(&hub->lock, flags);
		return;
	}

	/* System status consists of a two-word header and two 16-bit fields. */
	if (FIELD_GET(GENMASK(7, 0), words[0]) != HUB_TAG_SYS ||
	    FIELD_GET(GENMASK(15, 8), words[0]) != HUB_CMD_STATUS ||
	    FIELD_GET(GENMASK(31, 16), words[1]) != sizeof(u32))
		return;

	status = FIELD_GET(GENMASK(15, 0), words[2]);
	switch (status) {
	case HUB_STATUS_MIN_READY:
		dev_info(client->dev, "sensor hub bootloader ready\n");
		spin_lock_irqsave(&hub->lock, flags);
		if (hub->detect_on_ready) {
			hub->detect_on_ready = false;
			schedule_work(&hub->detect);
		}
		spin_unlock_irqrestore(&hub->lock, flags);
		break;
	case HUB_STATUS_READY:
		complete_all(&hub->firmware_ready);
		dev_info(client->dev, "sensor hub firmware ready\n");
		break;
	default:
		return;
	}
	complete_all(&hub->ready);
}

static int kirin710_sensorhub_configure(struct device *dev, const struct resource *shared,
				      const struct resource *timer)
{
	void __iomem *config, *counter;
	u32 high, next, low;
	u64 boottime, count;
	int retry;

	/* Firmware uses the last 4 KiB of the reserved sensorhub-share-mem node. */
	config = devm_ioremap_wc(dev, shared->end - SZ_4K + 1, SZ_4K);
	counter = devm_ioremap(dev, timer->start, resource_size(timer));
	if (!config || !counter)
		return -ENOMEM;

	for (retry = 0; retry < 3; retry++) {
		high = readl(counter + HUB_COUNTER_HIGH);
		low = readl(counter + HUB_COUNTER_LOW);
		next = readl(counter + HUB_COUNTER_HIGH);
		if (next == high)
			break;
	}
	if (next != high)
		return -EIO;

	boottime = ktime_get_boottime_ns();
	count = ((u64)high << 32) | low;
	memset_io(config, 0, HUB_CONFIG_SIZE);
	writel(HUB_LOG_INFO, config + HUB_CONFIG_LOG_LEVEL);
	writeq(count, config + HUB_CONFIG_COUNTER);
	writeq(boottime, config + HUB_CONFIG_BOOTTIME);
	wmb();
	return 0;
}

static void kirin710_sensorhub_release_channel(void *data)
{
	mbox_free_channel(data);
}

static void kirin710_sensorhub_stop_detection(void *data)
{
	struct kirin710_sensorhub *hub = data;
	unsigned long flags;

	spin_lock_irqsave(&hub->lock, flags);
	hub->detect_on_ready = false;
	spin_unlock_irqrestore(&hub->lock, flags);
	cancel_work_sync(&hub->detect);
}

static int kirin710_sensorhub_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *ipc __free(device_node) =
		of_find_compatible_node(NULL, NULL, "huawei,sensorhub_ipc_cfg");
	struct device_node *reserved __free(device_node) =
		of_find_node_by_path("/reserved-memory/sensorhub-share-mem");
	struct device_node *shmem __free(device_node) =
		of_find_node_by_path("/reserved-memory/sensorhub-shmem");
	struct device_node *counter __free(device_node) =
		of_find_compatible_node(NULL, NULL, "hisilicon,syscounter-driver");
	struct kirin710_sensorhub *hub;
	struct resource shared, timer, pool;
	struct mbox_chan *tx, *rx;
	u32 tx_index, rx_index;
	int ret;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return -ENODEV;

	if (!ipc || !reserved || !counter || !shmem ||
	    !of_property_read_bool(shmem, "no-map") || of_address_to_resource(shmem, 0, &pool) ||
	    resource_size(&pool) != SZ_256K ||
	    of_property_read_u32(ipc, "AP_IOM_MBX_NUM", &tx_index) ||
	    of_property_read_u32(ipc, "IOM_AP_MBX_NUM", &rx_index) ||
	    tx_index != HUB_TX_CHANNEL || rx_index != HUB_RX_CHANNEL ||
	    !of_property_read_bool(reserved, "no-map") ||
	    of_address_to_resource(reserved, 0, &shared) ||
	    resource_size(&shared) != SZ_512K ||
	    of_address_to_resource(counter, 0, &timer) ||
	    resource_size(&timer) < HUB_COUNTER_HIGH + sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "invalid sensor hub resources\n");

	hub = devm_kzalloc(dev, sizeof(*hub), GFP_KERNEL);
	if (!hub)
		return -ENOMEM;
	hub->rx_memory = devm_ioremap_wc(dev, pool.start + HUB_SHMEM_START, HUB_SHMEM_RX_SIZE);
	if (!hub->rx_memory)
		return -ENOMEM;

	init_completion(&hub->ready);
	init_completion(&hub->firmware_ready);
	init_completion(&hub->sample_ready);
	mutex_init(&hub->sample_lock);
	init_completion(&hub->reply);
	spin_lock_init(&hub->lock);
	mutex_init(&hub->tx_lock);
	INIT_WORK(&hub->detect, kirin710_sensorhub_detect);
	hub->client.dev = dev;
	hub->client.rx_callback = kirin710_sensorhub_receive;
	hub->client.tx_block = true;
	hub->client.tx_tout = 2000;

	rx = kirin710_mbox_request_channel(&hub->client, rx_index);
	if (IS_ERR(rx))
		return dev_err_probe(dev, PTR_ERR(rx), "requesting sensor hub RX mailbox\n");
	ret = devm_add_action_or_reset(dev, kirin710_sensorhub_release_channel, rx);
	if (ret)
		return ret;

	tx = kirin710_mbox_request_channel(&hub->client, tx_index);
	if (IS_ERR(tx))
		return dev_err_probe(dev, PTR_ERR(tx), "requesting sensor hub TX mailbox\n");
	ret = devm_add_action_or_reset(dev, kirin710_sensorhub_release_channel, tx);
	if (ret)
		return ret;

	ret = kirin710_sensorhub_configure(dev, &shared, &timer);
	if (ret)
		return dev_err_probe(dev, ret, "initializing sensor hub shared configuration\n");

	hub->startup[0] = HUB_STARTUP;
	hub->tx = tx;
	ret = devm_add_action_or_reset(dev, kirin710_sensorhub_stop_detection, hub);
	if (ret)
		return ret;
	mutex_lock(&hub->tx_lock);
	spin_lock_irq(&hub->lock);
	hub->detect_on_ready = true;
	spin_unlock_irq(&hub->lock);
	ret = mbox_send_message(tx, hub->startup);
	mutex_unlock(&hub->tx_lock);
	if (ret < 0)
		return dev_err_probe(dev, ret, "sending sensor hub startup request\n");

	/* Retain the receive channel if the firmware reports readiness late. */
	if (!wait_for_completion_timeout(&hub->ready, msecs_to_jiffies(2000)))
		dev_warn(dev, "sensor hub did not report boot status within two seconds\n");

	return kirin710_android_register(hub);
}

static const struct of_device_id kirin710_sensorhub_match[] = {
	{ .compatible = "huawei,sensorhub_status" },
	{ }
};
MODULE_DEVICE_TABLE(of, kirin710_sensorhub_match);

static struct platform_driver kirin710_sensorhub_driver = {
	.probe = kirin710_sensorhub_probe,
	.driver = {
		.name = "kirin710-sensorhub",
		.of_match_table = kirin710_sensorhub_match,
	},
};
module_platform_driver(kirin710_sensorhub_driver);

MODULE_DESCRIPTION("Kirin 710 sensor hub boot transport");
MODULE_LICENSE("GPL");
