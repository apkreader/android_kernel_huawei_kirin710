#include <linux/init.h>
// SPDX-License-Identifier: GPL-2.0-only

#include <linux/clk.h>
#ifdef CONFIG_ARM64
#include <asm/cacheflush.h>
#include <asm/neon.h>
#include <asm/simd.h>
#include <linux/atomic.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/dma-mapping.h>
#include <linux/of_reserved_mem.h>
#include <linux/vmalloc.h>
#include <linux/font.h>
#include <generated/utsrelease.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_shmem_helper.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_vblank.h>

#define MARIE_NUM_OVERLAYS	3
#define MARIE_NUM_PLANES	(1 + MARIE_NUM_OVERLAYS)

struct marie_dss_rch {
	const char *name;
	u8 rch_id;
	u32 dma_off;
	u32 dfc_off;
	u32 mif_off;
	u32 aif_off;
	u32 mutex_off;
	u32 flush_off;
	u32 ov_oen_off;
	u32 starty_off;
	u8 smmu_sid;
	u8 smmu_cnt;
};

static const struct marie_dss_rch marie_dss_rchs[MARIE_NUM_PLANES] = {
	{ "D2", 6, 0x50000, 0x50100, 0x0a0e0, 0x070c0, 0x10848, 0x10118, 0x10178, 0x101d8, 16, 1 },
	{ "D3", 7, 0x51000, 0x51100, 0x0a100, 0x070e0, 0x1084c, 0x1011c, 0x1017c, 0x101dc, 17, 1 },
	{ "D0", 0, 0x52000, 0x52100, 0x0a020, 0x07000, 0x10830, 0x10100, 0x10160, 0x101c0,  0, 4 },
	{ "D1", 1, 0x53000, 0x53100, 0x0a040, 0x07020, 0x10834, 0x10104, 0x10164, 0x101c4,  4, 4 },
};

static bool marie_fb_is_wc;
static bool marie_cma_ready;
static bool marie_ovl_active;
static u32 marie_dss_default_stride;
static u32 marie_dss_default_buf_ctrl;
static void *marie_fb_buf[3];
static u32 marie_fb_phys[3];
static DEFINE_SPINLOCK(marie_dss_lock);
static unsigned int marie_front_idx;
static unsigned int marie_queued_idx;
static void __iomem *marie_dss_base;
static u32 marie_dss_dma_off;
static u32 marie_dss_flush_off;
static bool marie_dss_tribuf;
static bool marie_dss_vsync_ready;
static struct drm_crtc *marie_drm_crtc;

static irqreturn_t marie_dss_vsync_isr(int irq, void *data)
{
	u32 s1 = readl(marie_dss_base + 0x12224); /* GLB_CPU_PDP_INTS */
	u32 s2 = readl(marie_dss_base + 0x7d248); /* LDI_CPU_ITF_INTS */

	if (s2)
		writel(s2, marie_dss_base + 0x7d248);
	if (s1)
		writel(s1, marie_dss_base + 0x12224);

	if (s2 & BIT(4)) { /* BIT_VSYNC */
		unsigned long flags;
		struct drm_crtc *crtc;

		spin_lock_irqsave(&marie_dss_lock, flags);
		marie_front_idx = marie_queued_idx;
		spin_unlock_irqrestore(&marie_dss_lock, flags);

		crtc = smp_load_acquire(&marie_drm_crtc);
		if (crtc)
			drm_crtc_handle_vblank(crtc);
	}
	return IRQ_HANDLED;
}

static void marie_dss_init(u32 fb_phys0, u32 fb_phys1, u32 fb_phys2)
{
	static const struct {
		const char *name;
		u32 dma_off;
		u32 flush_off;
	} rchs[] = {
		{ "D0", 0x52000, 0x10100 },
		{ "D1", 0x53000, 0x10104 },
		{ "V1", 0x28000, 0x10110 },
		{ "G1", 0x40000, 0x10114 },
		{ "D2", 0x50000, 0x10118 },
		{ "D3", 0x51000, 0x1011c },
	};
	struct device_node *np;
	int i, irq, ret;
	u32 msk;

	if (!of_machine_is_compatible("hisilicon,kirin710"))
		return;

	marie_dss_base = ioremap(0xe8600000, 0xc0000);
	if (!marie_dss_base)
		return;

	for (i = 0; i < ARRAY_SIZE(rchs); i++) {
		u32 addr = readl(marie_dss_base + rchs[i].dma_off + 0x60);

		/* Match any scanout address inside the bootloader logo-buffer */
		if (addr >= 0x18c00000U && addr < 0x1bc00000U) {
			marie_dss_dma_off = rchs[i].dma_off;
			marie_dss_flush_off = rchs[i].flush_off;
			marie_dss_default_stride = readl(marie_dss_base + rchs[i].dma_off + 0x64);
			marie_dss_default_buf_ctrl = readl(marie_dss_base + rchs[i].dma_off + 0x800);
			pr_info("kirin710-dss: active RCH_%s scanout at 0x%08x (buf_ctrl=0x%08x)\n",
				rchs[i].name, addr, marie_dss_default_buf_ctrl);
			break;
		}
	}

	/* Ensure SMMU bypass + MIF physical mode + AIF0 AXI_CHN0 for D2/D3/D0/D1 */
	if (marie_dss_dma_off) {
		for (i = 0; i < MARIE_NUM_PLANES; i++) {
			const struct marie_dss_rch *rch = &marie_dss_rchs[i];
			u8 s;
			u32 v;

			for (s = 0; s < rch->smmu_cnt; s++) {
				u32 off = 0x80020 + (rch->smmu_sid + s) * 4;

				writel(readl(marie_dss_base + off) | BIT(0), marie_dss_base + off);
			}
			v = readl(marie_dss_base + rch->mif_off + 0x04);
			writel(v | BIT(5), marie_dss_base + rch->mif_off + 0x04);
			v = readl(marie_dss_base + rch->aif_off + 0x00);
			writel(v & ~(BIT(0) | (0x7U << 8)), marie_dss_base + rch->aif_off + 0x00);
		}
	}

	np = of_find_node_by_path("/framebuffer@E8600000");
	if (np) {
		irq = of_irq_get(np, 0);
		of_node_put(np);
		if (irq > 0) {
			writel(0xffffffffU, marie_dss_base + 0x7d248);
			writel(0xffffffffU, marie_dss_base + 0x12224);
			ret = request_irq(irq, marie_dss_vsync_isr, IRQF_SHARED,
					  "kirin710-dss-vsync", marie_dss_base);
			if (!ret) {
				msk = readl(marie_dss_base + 0x12228);
				writel(msk & ~BIT(16), marie_dss_base + 0x12228);
				msk = readl(marie_dss_base + 0x7d24c);
				writel(msk & ~BIT(4), marie_dss_base + 0x7d24c);
				marie_dss_vsync_ready = true;
			}
		}
	}

	if (marie_dss_dma_off && marie_fb_buf[1] && marie_fb_buf[2] && marie_dss_vsync_ready) {
		marie_fb_phys[0] = fb_phys0;
		marie_fb_phys[1] = fb_phys1;
		marie_fb_phys[2] = fb_phys2;
		marie_dss_tribuf = true;
		pr_info("kirin710-dss: triple-buffering and hardware vblank enabled\n");
	}
}

static int marie_simpledrm_enable_vblank(struct drm_crtc *crtc)
{
	return 0;
}

static void marie_simpledrm_disable_vblank(struct drm_crtc *crtc)
{
}

extern int marie_lm36274_set_brightness(unsigned int brightness);

static bool marie_is_charger_mode(void)
{
	return saved_command_line &&
	       strstr(saved_command_line, "androidboot.mode=charger") != NULL;
}

static void marie_simpledrm_crtc_atomic_enable(struct drm_crtc *crtc,
					       struct drm_atomic_state *state)
{
	if (crtc->dev->num_crtcs)
		drm_crtc_vblank_on(crtc);
	if (marie_is_charger_mode())
		marie_lm36274_set_brightness(128);
}

static void marie_simpledrm_crtc_atomic_disable(struct drm_crtc *crtc,
						struct drm_atomic_state *state)
{
	if (marie_is_charger_mode())
		marie_lm36274_set_brightness(0);
	if (crtc->dev->num_crtcs)
		drm_crtc_vblank_off(crtc);
}

static void marie_dss_commit_ovl0(struct drm_crtc *crtc,
				  struct drm_atomic_state *state);

static void marie_simpledrm_crtc_atomic_flush(struct drm_crtc *crtc,
					      struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_pending_vblank_event *event = crtc_state->event;

	marie_dss_commit_ovl0(crtc, state);

	if (!event)
		return;

	crtc_state->event = NULL;
	spin_lock_irq(&crtc->dev->event_lock);
	if (crtc->dev->num_crtcs && drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irq(&crtc->dev->event_lock);
}

static void marie_simpledrm_atomic_commit_tail(struct drm_atomic_state *old_state)
{
	struct drm_device *dev = old_state->dev;

	drm_atomic_helper_commit_modeset_disables(dev, old_state);
	drm_atomic_helper_commit_modeset_enables(dev, old_state);
	drm_atomic_helper_commit_planes(dev, old_state, 0);
	drm_atomic_helper_fake_vblank(old_state);
	drm_atomic_helper_commit_hw_done(old_state);
	drm_atomic_helper_wait_for_flip_done(dev, old_state);
	drm_atomic_helper_cleanup_planes(dev, old_state);
}

static const struct drm_mode_config_helper_funcs marie_simpledrm_mode_config_helper_funcs = {
	.atomic_commit_tail = marie_simpledrm_atomic_commit_tail,
};

static int marie_simpledrm_dumb_create(struct drm_file *file_priv,
				       struct drm_device *dev,
				       struct drm_mode_create_dumb *args)
{
	if (file_priv && file_priv->filp && marie_cma_ready &&
	    args->bpp == 32 && args->width >= 16 && args->height >= 16) {
		args->pitch = ALIGN(args->width * 4U, 64U);
		if (!drm_gem_dma_dumb_create(file_priv, dev, args))
			return 0;
	}
	return drm_gem_shmem_dumb_create(file_priv, dev, args);
}

static void marie_neon_copy_row(u8 *dst, const u8 *src, unsigned int pixels)
{
	unsigned int blocks = pixels >> 4;
	unsigned int rem = pixels & 15;

	if (blocks) {
		asm volatile(
			".arch_extension simd\n"
			"1:\n"
			"prfm pldl1strm, [%[src], #256]\n"
			"ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%[src]], #64\n"
			"st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%[dst]], #64\n"
			"subs %w[cnt], %w[cnt], #1\n"
			"b.ne 1b\n"
			: [src] "+r" (src), [dst] "+r" (dst), [cnt] "+r" (blocks)
			:
			: "v0", "v1", "v2", "v3", "cc", "memory"
		);
	}
	if (rem)
		memcpy(dst, src, rem * 4);
}

static void marie_neon_rb_swap_row(u8 *dst, const u8 *src, unsigned int pixels)
{
	static const u8 rb_mask[16] __aligned(16) = {
		2, 1, 0, 3,  6, 5, 4, 7,  10, 9, 8, 11,  14, 13, 12, 15
	};
	unsigned int blocks = pixels >> 4;
	unsigned int rem = pixels & 15;

	if (blocks) {
		asm volatile(
			".arch_extension simd\n"
			"ld1 {v4.16b}, [%[mask]]\n"
			"1:\n"
			"prfm pldl1strm, [%[src], #256]\n"
			"ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%[src]], #64\n"
			"tbl v0.16b, {v0.16b}, v4.16b\n"
			"tbl v1.16b, {v1.16b}, v4.16b\n"
			"tbl v2.16b, {v2.16b}, v4.16b\n"
			"tbl v3.16b, {v3.16b}, v4.16b\n"
			"st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%[dst]], #64\n"
			"subs %w[cnt], %w[cnt], #1\n"
			"b.ne 1b\n"
			: [src] "+r" (src), [dst] "+r" (dst), [cnt] "+r" (blocks)
			: [mask] "r" (rb_mask)
			: "v0", "v1", "v2", "v3", "v4", "cc", "memory"
		);
	}
	while (rem--) {
		u32 p = *(const u32 *)src;
		src += 4;
		*(u32 *)dst = (p & 0xff00ff00U) | ((p & 0x00ff0000U) >> 16) | ((p & 0x000000ffU) << 16);
		dst += 4;
	}
}
#endif
#include <linux/of_clk.h>
#include <linux/minmax.h>
#include <linux/of_address.h>
#include <linux/platform_data/simplefb.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_aperture.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_panic.h>
#include <drm/drm_probe_helper.h>

#define DRIVER_NAME	"simpledrm"
#define DRIVER_DESC	"DRM driver for simple-framebuffer platform devices"
#define DRIVER_DATE	"20200625"
#define DRIVER_MAJOR	1
#define DRIVER_MINOR	0

/*
 * Helpers for simplefb
 */

static int
simplefb_get_validated_int(struct drm_device *dev, const char *name,
			   uint32_t value)
{
	if (value > INT_MAX) {
		drm_err(dev, "simplefb: invalid framebuffer %s of %u\n",
			name, value);
		return -EINVAL;
	}
	return (int)value;
}

static int
simplefb_get_validated_int0(struct drm_device *dev, const char *name,
			    uint32_t value)
{
	if (!value) {
		drm_err(dev, "simplefb: invalid framebuffer %s of %u\n",
			name, value);
		return -EINVAL;
	}
	return simplefb_get_validated_int(dev, name, value);
}

static const struct drm_format_info *
simplefb_get_validated_format(struct drm_device *dev, const char *format_name)
{
	static const struct simplefb_format formats[] = SIMPLEFB_FORMATS;
	const struct simplefb_format *fmt = formats;
	const struct simplefb_format *end = fmt + ARRAY_SIZE(formats);
	const struct drm_format_info *info;

	if (!format_name) {
		drm_err(dev, "simplefb: missing framebuffer format\n");
		return ERR_PTR(-EINVAL);
	}

	while (fmt < end) {
		if (!strcmp(format_name, fmt->name)) {
			info = drm_format_info(fmt->fourcc);
			if (!info)
				return ERR_PTR(-EINVAL);
			return info;
		}
		++fmt;
	}

	drm_err(dev, "simplefb: unknown framebuffer format %s\n",
		format_name);

	return ERR_PTR(-EINVAL);
}

static int
simplefb_get_width_pd(struct drm_device *dev,
		      const struct simplefb_platform_data *pd)
{
	return simplefb_get_validated_int0(dev, "width", pd->width);
}

static int
simplefb_get_height_pd(struct drm_device *dev,
		       const struct simplefb_platform_data *pd)
{
	return simplefb_get_validated_int0(dev, "height", pd->height);
}

static int
simplefb_get_stride_pd(struct drm_device *dev,
		       const struct simplefb_platform_data *pd)
{
	return simplefb_get_validated_int(dev, "stride", pd->stride);
}

static const struct drm_format_info *
simplefb_get_format_pd(struct drm_device *dev,
		       const struct simplefb_platform_data *pd)
{
	return simplefb_get_validated_format(dev, pd->format);
}

static int
simplefb_read_u32_of(struct drm_device *dev, struct device_node *of_node,
		     const char *name, u32 *value)
{
	int ret = of_property_read_u32(of_node, name, value);

	if (ret)
		drm_err(dev, "simplefb: cannot parse framebuffer %s: error %d\n",
			name, ret);
	return ret;
}

static int
simplefb_read_string_of(struct drm_device *dev, struct device_node *of_node,
			const char *name, const char **value)
{
	int ret = of_property_read_string(of_node, name, value);

	if (ret)
		drm_err(dev, "simplefb: cannot parse framebuffer %s: error %d\n",
			name, ret);
	return ret;
}

static int
simplefb_get_width_of(struct drm_device *dev, struct device_node *of_node)
{
	u32 width;
	int ret = simplefb_read_u32_of(dev, of_node, "width", &width);

	if (ret)
		return ret;
	return simplefb_get_validated_int0(dev, "width", width);
}

static int
simplefb_get_height_of(struct drm_device *dev, struct device_node *of_node)
{
	u32 height;
	int ret = simplefb_read_u32_of(dev, of_node, "height", &height);

	if (ret)
		return ret;
	return simplefb_get_validated_int0(dev, "height", height);
}

static int
simplefb_get_stride_of(struct drm_device *dev, struct device_node *of_node)
{
	u32 stride;
	int ret = simplefb_read_u32_of(dev, of_node, "stride", &stride);

	if (ret)
		return ret;
	return simplefb_get_validated_int(dev, "stride", stride);
}

static const struct drm_format_info *
simplefb_get_format_of(struct drm_device *dev, struct device_node *of_node)
{
	const char *format;
	int ret = simplefb_read_string_of(dev, of_node, "format", &format);

	if (ret)
		return ERR_PTR(ret);
	return simplefb_get_validated_format(dev, format);
}

static struct resource *
simplefb_get_memory_of(struct drm_device *dev, struct device_node *of_node)
{
	struct device_node *np;
	struct resource *res;
	int err;

	np = of_parse_phandle(of_node, "memory-region", 0);
	if (!np)
		return NULL;

	res = devm_kzalloc(dev->dev, sizeof(*res), GFP_KERNEL);
	if (!res)
		return ERR_PTR(-ENOMEM);

	err = of_address_to_resource(np, 0, res);
	if (err)
		return ERR_PTR(err);

	if (of_property_present(of_node, "reg"))
		drm_warn(dev, "preferring \"memory-region\" over \"reg\" property\n");

	return res;
}

/*
 * Simple Framebuffer device
 */

struct simpledrm_device {
	struct drm_device dev;

	/* clocks */
#if defined CONFIG_OF && defined CONFIG_COMMON_CLK
	unsigned int clk_count;
	struct clk **clks;
#endif
	/* regulators */
#if defined CONFIG_OF && defined CONFIG_REGULATOR
	unsigned int regulator_count;
	struct regulator **regulators;
#endif
	/* power-domains */
#if defined CONFIG_OF && defined CONFIG_PM_GENERIC_DOMAINS
	int pwr_dom_count;
	struct device **pwr_dom_devs;
	struct device_link **pwr_dom_links;
#endif

	/* simplefb settings */
	struct drm_display_mode mode;
	const struct drm_format_info *format;
	unsigned int pitch;

	/* memory management */
	struct iosys_map screen_base;

	/* modesetting */
	uint32_t formats[8];
	size_t nformats;
	struct drm_plane primary_plane;
#ifdef CONFIG_ARM64
	struct drm_plane overlay_planes[MARIE_NUM_OVERLAYS];
#endif
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
};

static struct simpledrm_device *simpledrm_device_of_dev(struct drm_device *dev)
{
	return container_of(dev, struct simpledrm_device, dev);
}

/*
 * Hardware
 */

#if defined CONFIG_OF && defined CONFIG_COMMON_CLK
/*
 * Clock handling code.
 *
 * Here we handle the clocks property of our "simple-framebuffer" dt node.
 * This is necessary so that we can make sure that any clocks needed by
 * the display engine that the bootloader set up for us (and for which it
 * provided a simplefb dt node), stay up, for the life of the simplefb
 * driver.
 *
 * When the driver unloads, we cleanly disable, and then release the clocks.
 *
 * We only complain about errors here, no action is taken as the most likely
 * error can only happen due to a mismatch between the bootloader which set
 * up simplefb, and the clock definitions in the device tree. Chances are
 * that there are no adverse effects, and if there are, a clean teardown of
 * the fb probe will not help us much either. So just complain and carry on,
 * and hope that the user actually gets a working fb at the end of things.
 */

static void simpledrm_device_release_clocks(void *res)
{
	struct simpledrm_device *sdev = res;
	unsigned int i;

	for (i = 0; i < sdev->clk_count; ++i) {
		if (sdev->clks[i]) {
			clk_disable_unprepare(sdev->clks[i]);
			clk_put(sdev->clks[i]);
		}
	}
}

static int simpledrm_device_init_clocks(struct simpledrm_device *sdev)
{
	struct drm_device *dev = &sdev->dev;
	struct platform_device *pdev = to_platform_device(dev->dev);
	struct device_node *of_node = pdev->dev.of_node;
	struct clk *clock;
	unsigned int i;
	int ret;

	if (dev_get_platdata(&pdev->dev) || !of_node)
		return 0;

	sdev->clk_count = of_clk_get_parent_count(of_node);
	if (!sdev->clk_count)
		return 0;

	sdev->clks = drmm_kzalloc(dev, sdev->clk_count * sizeof(sdev->clks[0]),
				  GFP_KERNEL);
	if (!sdev->clks)
		return -ENOMEM;

	for (i = 0; i < sdev->clk_count; ++i) {
		clock = of_clk_get(of_node, i);
		if (IS_ERR(clock)) {
			ret = PTR_ERR(clock);
			if (ret == -EPROBE_DEFER)
				goto err;
			drm_err(dev, "clock %u not found: %d\n", i, ret);
			continue;
		}
		ret = clk_prepare_enable(clock);
		if (ret) {
			drm_err(dev, "failed to enable clock %u: %d\n",
				i, ret);
			clk_put(clock);
			continue;
		}
		sdev->clks[i] = clock;
	}

	return devm_add_action_or_reset(&pdev->dev,
					simpledrm_device_release_clocks,
					sdev);

err:
	while (i) {
		--i;
		if (sdev->clks[i]) {
			clk_disable_unprepare(sdev->clks[i]);
			clk_put(sdev->clks[i]);
		}
	}
	return ret;
}
#else
static int simpledrm_device_init_clocks(struct simpledrm_device *sdev)
{
	return 0;
}
#endif

#if defined CONFIG_OF && defined CONFIG_REGULATOR

#define SUPPLY_SUFFIX "-supply"

/*
 * Regulator handling code.
 *
 * Here we handle the num-supplies and vin*-supply properties of our
 * "simple-framebuffer" dt node. This is necessary so that we can make sure
 * that any regulators needed by the display hardware that the bootloader
 * set up for us (and for which it provided a simplefb dt node), stay up,
 * for the life of the simplefb driver.
 *
 * When the driver unloads, we cleanly disable, and then release the
 * regulators.
 *
 * We only complain about errors here, no action is taken as the most likely
 * error can only happen due to a mismatch between the bootloader which set
 * up simplefb, and the regulator definitions in the device tree. Chances are
 * that there are no adverse effects, and if there are, a clean teardown of
 * the fb probe will not help us much either. So just complain and carry on,
 * and hope that the user actually gets a working fb at the end of things.
 */

static void simpledrm_device_release_regulators(void *res)
{
	struct simpledrm_device *sdev = res;
	unsigned int i;

	for (i = 0; i < sdev->regulator_count; ++i) {
		if (sdev->regulators[i]) {
			regulator_disable(sdev->regulators[i]);
			regulator_put(sdev->regulators[i]);
		}
	}
}

static void marie_display_release_clk(void *data)
{
	clk_disable_unprepare(data);
}

static int marie_display_get_media_supply(struct simpledrm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	struct device_node *fb __free(device_node) =
		of_find_compatible_node(NULL, NULL, "hisilicon,hisifb");
	struct device_node *dss __free(device_node) = NULL;
	struct device_node *bus __free(device_node) = NULL;
	struct clk *bus_clk;
	static const char * const scanout_names[] = { "clk_edc0", "clk_ldi0" };
	struct clk *scanout[ARRAY_SIZE(scanout_names)];
	struct regulator *supply;
	unsigned int i;
	int ret;

	/* Firmware DSS scans out via vivobus, which in turn holds media_subsys. */
	if (!fb || !of_find_property(fb, "regulator_media_subsys-supply", NULL))
		return 0;
	dss = of_parse_phandle(fb, "regulator_dsssubsys-supply", 0);
	bus = of_parse_phandle(dss, "dsssubsys-supply", 0);
	if (!bus)
		return -ENODEV;
	/* The bootloader is scanning out while the MEDIA1 clocks are registering. */
	bus_clk = of_clk_get(bus, 0);
	if (IS_ERR(bus_clk))
		return PTR_ERR(bus_clk);
	ret = clk_get_rate(bus_clk) ? 0 : -EPROBE_DEFER;
	clk_put(bus_clk);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(scanout); i++) {
		scanout[i] = devm_get_clk_from_child(dev, fb, scanout_names[i]);
		if (IS_ERR(scanout[i]))
			return dev_err_probe(dev, PTR_ERR(scanout[i]), "getting %s\n", scanout_names[i]);
	}
	sdev->regulators = drmm_kzalloc(&sdev->dev, sizeof(*sdev->regulators),
					GFP_KERNEL);
	if (!sdev->regulators)
		return -ENOMEM;
	supply = of_regulator_get_optional(dev, dss, "dsssubsys");
	if (IS_ERR(supply))
		return dev_err_probe(dev, PTR_ERR(supply), "getting display media supply\n");
	ret = regulator_enable(supply);
	if (ret) {
		regulator_put(supply);
		return dev_err_probe(dev, ret, "enabling display media supply\n");
	}
	sdev->regulators[0] = supply;
	sdev->regulator_count = 1;
	ret = devm_add_action_or_reset(dev, simpledrm_device_release_regulators, sdev);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(scanout); i++) {
		ret = clk_prepare_enable(scanout[i]);
		if (ret)
			return dev_err_probe(dev, ret, "enabling %s\n", scanout_names[i]);
		ret = devm_add_action_or_reset(dev, marie_display_release_clk, scanout[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int simpledrm_device_init_regulators(struct simpledrm_device *sdev)
{
	struct drm_device *dev = &sdev->dev;
	struct platform_device *pdev = to_platform_device(dev->dev);
	struct device_node *of_node = pdev->dev.of_node;
	struct property *prop;
	struct regulator *regulator;
	const char *p;
	unsigned int count = 0, i = 0;
	int ret;

	if (IS_REACHABLE(CONFIG_REGULATOR_KIRIN710_MEDIA) && dev_get_platdata(&pdev->dev) &&
	    of_machine_is_compatible("hisilicon,kirin710"))
		return marie_display_get_media_supply(sdev);
	if (dev_get_platdata(&pdev->dev) || !of_node)
		return 0;

	/* Count the number of regulator supplies */
	for_each_property_of_node(of_node, prop) {
		p = strstr(prop->name, SUPPLY_SUFFIX);
		if (p && p != prop->name)
			++count;
	}

	if (!count)
		return 0;

	sdev->regulators = drmm_kzalloc(dev,
					count * sizeof(sdev->regulators[0]),
					GFP_KERNEL);
	if (!sdev->regulators)
		return -ENOMEM;

	for_each_property_of_node(of_node, prop) {
		char name[32]; /* 32 is max size of property name */
		size_t len;

		p = strstr(prop->name, SUPPLY_SUFFIX);
		if (!p || p == prop->name)
			continue;
		len = strlen(prop->name) - strlen(SUPPLY_SUFFIX) + 1;
		strscpy(name, prop->name, min(sizeof(name), len));

		regulator = regulator_get_optional(&pdev->dev, name);
		if (IS_ERR(regulator)) {
			ret = PTR_ERR(regulator);
			if (ret == -EPROBE_DEFER)
				goto err;
			drm_err(dev, "regulator %s not found: %d\n",
				name, ret);
			continue;
		}

		ret = regulator_enable(regulator);
		if (ret) {
			drm_err(dev, "failed to enable regulator %u: %d\n",
				i, ret);
			regulator_put(regulator);
			continue;
		}

		sdev->regulators[i++] = regulator;
	}
	sdev->regulator_count = i;

	return devm_add_action_or_reset(&pdev->dev,
					simpledrm_device_release_regulators,
					sdev);

err:
	while (i) {
		--i;
		if (sdev->regulators[i]) {
			regulator_disable(sdev->regulators[i]);
			regulator_put(sdev->regulators[i]);
		}
	}
	return ret;
}
#else
static int simpledrm_device_init_regulators(struct simpledrm_device *sdev)
{
	return 0;
}
#endif

#if defined CONFIG_OF && defined CONFIG_PM_GENERIC_DOMAINS
/*
 * Generic power domain handling code.
 *
 * Here we handle the power-domains properties of our "simple-framebuffer"
 * dt node. This is only necessary if there is more than one power-domain.
 * A single power-domains is handled automatically by the driver core. Multiple
 * power-domains have to be handled by drivers since the driver core can't know
 * the correct power sequencing. Power sequencing is not an issue for simpledrm
 * since the bootloader has put the power domains already in the correct state.
 * simpledrm has only to ensure they remain active for its lifetime.
 *
 * When the driver unloads, we detach from the power-domains.
 *
 * We only complain about errors here, no action is taken as the most likely
 * error can only happen due to a mismatch between the bootloader which set
 * up the "simple-framebuffer" dt node, and the PM domain providers in the
 * device tree. Chances are that there are no adverse effects, and if there are,
 * a clean teardown of the fb probe will not help us much either. So just
 * complain and carry on, and hope that the user actually gets a working fb at
 * the end of things.
 */
static void simpledrm_device_detach_genpd(void *res)
{
	int i;
	struct simpledrm_device *sdev = res;

	if (sdev->pwr_dom_count <= 1)
		return;

	for (i = sdev->pwr_dom_count - 1; i >= 0; i--) {
		if (sdev->pwr_dom_links[i])
			device_link_del(sdev->pwr_dom_links[i]);
		if (!IS_ERR_OR_NULL(sdev->pwr_dom_devs[i]))
			dev_pm_domain_detach(sdev->pwr_dom_devs[i], true);
	}
}

static int simpledrm_device_attach_genpd(struct simpledrm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	int i;

	sdev->pwr_dom_count = of_count_phandle_with_args(dev->of_node, "power-domains",
							 "#power-domain-cells");
	/*
	 * Single power-domain devices are handled by driver core nothing to do
	 * here. The same for device nodes without "power-domains" property.
	 */
	if (sdev->pwr_dom_count <= 1)
		return 0;

	sdev->pwr_dom_devs = devm_kcalloc(dev, sdev->pwr_dom_count,
					       sizeof(*sdev->pwr_dom_devs),
					       GFP_KERNEL);
	if (!sdev->pwr_dom_devs)
		return -ENOMEM;

	sdev->pwr_dom_links = devm_kcalloc(dev, sdev->pwr_dom_count,
						sizeof(*sdev->pwr_dom_links),
						GFP_KERNEL);
	if (!sdev->pwr_dom_links)
		return -ENOMEM;

	for (i = 0; i < sdev->pwr_dom_count; i++) {
		sdev->pwr_dom_devs[i] = dev_pm_domain_attach_by_id(dev, i);
		if (IS_ERR(sdev->pwr_dom_devs[i])) {
			int ret = PTR_ERR(sdev->pwr_dom_devs[i]);
			if (ret == -EPROBE_DEFER) {
				simpledrm_device_detach_genpd(sdev);
				return ret;
			}
			drm_warn(&sdev->dev,
				 "pm_domain_attach_by_id(%u) failed: %d\n", i, ret);
			continue;
		}

		sdev->pwr_dom_links[i] = device_link_add(dev,
							 sdev->pwr_dom_devs[i],
							 DL_FLAG_STATELESS |
							 DL_FLAG_PM_RUNTIME |
							 DL_FLAG_RPM_ACTIVE);
		if (!sdev->pwr_dom_links[i])
			drm_warn(&sdev->dev, "failed to link power-domain %d\n", i);
	}

	return devm_add_action_or_reset(dev, simpledrm_device_detach_genpd, sdev);
}
#else
static int simpledrm_device_attach_genpd(struct simpledrm_device *sdev)
{
	return 0;
}
#endif

/*
 * Modesetting
 */

static const uint64_t simpledrm_primary_plane_format_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

#ifdef CONFIG_ARM64
static u32 marie_get_plane_paddr(struct drm_framebuffer *fb)
{
	struct drm_gem_dma_object *dma_obj;
	u64 paddr;

	if (!marie_dss_tribuf || !fb || !fb->obj[0] ||
	    !fb->obj[0]->funcs || fb->obj[0]->funcs->vm_ops != &drm_gem_dma_vm_ops ||
	    (fb->pitches[0] & 15) != 0)
		return 0;

	if (fb->format->format != DRM_FORMAT_ABGR8888 &&
	    fb->format->format != DRM_FORMAT_XBGR8888 &&
	    fb->format->format != DRM_FORMAT_ARGB8888 &&
	    fb->format->format != DRM_FORMAT_XRGB8888)
		return 0;

	dma_obj = to_drm_gem_dma_obj(fb->obj[0]);
	paddr = (u64)dma_obj->dma_addr + fb->offsets[0];
	if (!paddr || paddr >= 0x100000000ULL)
		return 0;

	return (u32)paddr;
}

static bool marie_plane_can_hw_scanout(struct simpledrm_device *sdev,
				       struct drm_plane_state *st)
{
	u32 src_x, src_y, src_w, src_h;

	if (!st || !st->visible || !st->fb || !marie_get_plane_paddr(st->fb))
		return false;

	if ((st->src_x | st->src_y | st->src_w | st->src_h) & 0xffffU)
		return false;

	src_x = st->src_x >> 16;
	src_y = st->src_y >> 16;
	src_w = st->src_w >> 16;
	src_h = st->src_h >> 16;

	if (src_w < 4 || src_h < 2)
		return false;
	if (drm_rect_width(&st->dst) != (int)src_w ||
	    drm_rect_height(&st->dst) != (int)src_h)
		return false;
	if (st->dst.x1 < 0 || st->dst.y1 < 0 ||
	    st->dst.x2 > sdev->mode.hdisplay || st->dst.y2 > sdev->mode.vdisplay)
		return false;
	if (src_x + src_w > st->fb->width || src_y + src_h > st->fb->height)
		return false;

	return true;
}

static u32 marie_dss_ovl_alpha_reg(u32 fourcc, u16 pixel_blend_mode, u16 alpha16)
{
	struct ovl_alpha_cfg {
		u32 src_amode, src_gmode, alpha_offsrc, src_lmode, src_pmode, alpha_smode;
		u32 dst_amode, dst_gmode, alpha_offdst, dst_pmode, fix_mode;
	} cfg;
	bool has_alpha = (fourcc == DRM_FORMAT_ARGB8888 || fourcc == DRM_FORMAT_ABGR8888);
	u32 glb = alpha16 >> 8;

	if (pixel_blend_mode == DRM_MODE_BLEND_PREMULTI) {
		if (has_alpha) {
			if (glb < 0xff)
				cfg = (struct ovl_alpha_cfg){ 2, 1, 0, 0, 0, 0,  3, 2, 0, 0, 0 };
			else
				cfg = (struct ovl_alpha_cfg){ 3, 0, 0, 0, 1, 0,  1, 0, 0, 0, 0 };
		} else {
			if (glb < 0xff)
				cfg = (struct ovl_alpha_cfg){ 2, 2, 0, 0, 0, 0,  3, 2, 0, 0, 0 };
			else
				cfg = (struct ovl_alpha_cfg){ 0, 0, 0, 0, 0, 0,  1, 0, 0, 0, 0 };
		}
	} else if (pixel_blend_mode == DRM_MODE_BLEND_COVERAGE) {
		if (has_alpha) {
			if (glb < 0xff)
				cfg = (struct ovl_alpha_cfg){ 2, 1, 0, 0, 0, 0,  3, 1, 0, 0, 1 };
			else
				cfg = (struct ovl_alpha_cfg){ 3, 0, 0, 0, 1, 0,  3, 0, 0, 0, 1 };
		} else {
			if (glb < 0xff)
				cfg = (struct ovl_alpha_cfg){ 2, 2, 0, 0, 0, 0,  3, 2, 0, 0, 0 };
			else
				cfg = (struct ovl_alpha_cfg){ 0, 0, 0, 0, 0, 0,  1, 0, 0, 0, 0 };
		}
	} else {
		if (has_alpha)
			cfg = (struct ovl_alpha_cfg){ 0, 0, 0, 0, 0, 0,  1, 0, 0, 0, 0 };
		else
			cfg = (struct ovl_alpha_cfg){ 0, 0, 0, 0, 0, 1,  1, 0, 0, 0, 0 };
	}

	return (glb << 0) | (cfg.fix_mode << 8) | (cfg.dst_pmode << 9) |
	       (cfg.alpha_offdst << 10) | (cfg.dst_gmode << 12) | (cfg.dst_amode << 14) |
	       (glb << 16) | (cfg.alpha_smode << 24) | (cfg.src_pmode << 25) |
	       (cfg.src_lmode << 26) | (cfg.alpha_offdst << 27) | (cfg.src_gmode << 28) |
	       (cfg.src_amode << 30);
}

static void marie_dss_program_rch(const struct marie_dss_rch *rch,
				  struct drm_plane_state *st, u32 paddr,
				  unsigned int layer_idx)
{
	struct drm_framebuffer *fb = st->fb;
	u32 fourcc = fb->format->format;
	u32 pitch = fb->pitches[0];
	u32 src_x = st->src_x >> 16;
	u32 src_y = st->src_y >> 16;
	u32 src_w = st->src_w >> 16;
	u32 src_h = st->src_h >> 16;
	u32 dst_x = st->dst.x1;
	u32 dst_y = st->dst.y1;
	u32 dst_w = drm_rect_width(&st->dst);
	u32 dst_h = drm_rect_height(&st->dst);
	u32 aligned_left = src_x & ~3U;
	u32 aligned_right = (src_x + src_w - 1U) | 3U;
	u32 clip_left = src_x - aligned_left;
	u32 clip_right = aligned_right - (src_x + src_w - 1U);
	u32 aligned_w = aligned_right - aligned_left + 1U;
	u32 rdma_addr = paddr + src_y * pitch + aligned_left * 4U;
	u32 dma_fmt, dfc_fmt;
	u32 dma = rch->dma_off;
	u32 dfc = rch->dfc_off;
	u32 ovl_l = 0x60000U + layer_idx * 0x3cU;

	switch (fourcc) {
	case DRM_FORMAT_ARGB8888:
		dma_fmt = 5;
		dfc_fmt = 6;
		break;
	case DRM_FORMAT_XRGB8888:
		dma_fmt = 6;
		dfc_fmt = 5;
		break;
	case DRM_FORMAT_ABGR8888:
		dma_fmt = 5;
		dfc_fmt = 13;
		break;
	case DRM_FORMAT_XBGR8888:
	default:
		dma_fmt = 6;
		dfc_fmt = 12;
		break;
	}

	/* RDMA (shadowed registers only — never pulse CH_REG_DEFAULT mid-frame) */
	writel(aligned_left >> 2, marie_dss_base + dma + 0x00);
	writel(src_y, marie_dss_base + dma + 0x04);
	writel(aligned_right >> 2, marie_dss_base + dma + 0x08);
	writel(src_y + src_h - 1U, marie_dss_base + dma + 0x0c);
	writel(0, marie_dss_base + dma + 0x10);
	writel(0, marie_dss_base + dma + 0x14);
	writel(src_h - 1U, marie_dss_base + dma + 0x18);
	writel(dma_fmt << 3, marie_dss_base + dma + 0x1c);
	writel(0, marie_dss_base + dma + 0x20);
	writel(rdma_addr, marie_dss_base + dma + 0x60);
	writel(pitch >> 4, marie_dss_base + dma + 0x64);
	writel(0, marie_dss_base + dma + 0x68);
	writel(0, marie_dss_base + dma + 0xd0);
	writel(1, marie_dss_base + dma + 0xd4);
	if (marie_dss_default_buf_ctrl)
		writel(marie_dss_default_buf_ctrl, marie_dss_base + dma + 0x800);

	/* DFC */
	writel(((aligned_w - 1U) << 16) | (src_h - 1U), marie_dss_base + dfc + 0x00);
	writel(0, marie_dss_base + dfc + 0x04);
	writel(dfc_fmt << 1, marie_dss_base + dfc + 0x0c);
	writel((clip_left << 16) | clip_right, marie_dss_base + dfc + 0x10);
	writel(0, marie_dss_base + dfc + 0x14);
	writel(1, marie_dss_base + dfc + 0x18);
	writel(1, marie_dss_base + dfc + 0x1c);
	writel(0, marie_dss_base + dfc + 0x20);
	writel(0, marie_dss_base + dfc + 0x24);
	writel(3, marie_dss_base + dfc + 0x40);

	/* OVL0 layer */
	writel((dst_y << 16) | dst_x, marie_dss_base + ovl_l + 0x14);
	writel(((dst_y + dst_h - 1U) << 16) | (dst_x + dst_w - 1U),
	       marie_dss_base + ovl_l + 0x18);
	writel(0, marie_dss_base + ovl_l + 0x2c);
	writel(marie_dss_ovl_alpha_reg(fourcc, st->pixel_blend_mode, st->alpha),
	       marie_dss_base + ovl_l + 0x30);
	writel(1, marie_dss_base + ovl_l + 0x34);
	writel((dst_y << 16) | dst_x, marie_dss_base + ovl_l + 0x38);
	writel(((dst_y + dst_h - 1U) << 16) | (dst_x + dst_w - 1U),
	       marie_dss_base + ovl_l + 0x3c);

	/* MCTL channel routing + flush (STARTY unused on DSSv320 online OV0) */
	writel((1U << (layer_idx + 1U)) | 0x100U, marie_dss_base + rch->ov_oen_off);
	writel(1, marie_dss_base + rch->mutex_off);
	writel(1, marie_dss_base + rch->flush_off);
}

static void marie_dss_commit_ovl0(struct drm_crtc *crtc,
				  struct drm_atomic_state *state)
{
	struct drm_device *dev = crtc->dev;
	struct simpledrm_device *sdev = simpledrm_device_of_dev(dev);
	struct {
		unsigned int slot;
		struct drm_plane_state *st;
		u32 paddr;
	} active[MARIE_NUM_PLANES];
	unsigned int count = 0, i, j;
	u32 w = sdev->mode.hdisplay;
	u32 h = sdev->mode.vdisplay;
	u32 chn_ov_sel = 0xfffffff8U;
	unsigned long dflags;
	int idx;

	if (!marie_dss_tribuf || !marie_dss_base)
		return;

	for (i = 0; i < MARIE_NUM_PLANES; i++) {
		struct drm_plane *p = (i == 0) ? &sdev->primary_plane :
						 &sdev->overlay_planes[i - 1];
		struct drm_plane_state *st;
		u32 paddr;

		if (!p->dev)
			continue;
		st = drm_atomic_get_new_plane_state(state, p);
		if (!st)
			st = p->state;
		if (!st || !st->visible || !st->fb)
			continue;
		paddr = marie_get_plane_paddr(st->fb);
		if (!paddr) {
			/* Non-CMA shadow copy handled in primary atomic_update */
			return;
		}
		active[count].slot = i;
		active[count].st = st;
		active[count].paddr = paddr;
		count++;
	}

	if (!count)
		return;

	/* Sort active planes by normalized_zpos ascending */
	for (i = 1; i < count; i++) {
		for (j = i; j > 0 &&
		     active[j - 1].st->normalized_zpos > active[j].st->normalized_zpos; j--)
			swap(active[j - 1], active[j]);
	}

	if (!drm_dev_enter(dev, &idx))
		return;

	dsb(st);
	spin_lock_irqsave(&marie_dss_lock, dflags);

	writel(1, marie_dss_base + 0x10804); /* MCTL_CTL_MUTEX lock */

	/* Configure OVL0 base (shadowed registers only — never pulse OVL6_REG_DEFAULT mid-frame) */
	writel(((h - 1U) << 16) | (w - 1U), marie_dss_base + 0x60000);
	writel(0xff000000U, marie_dss_base + 0x60004);
	writel(0, marie_dss_base + 0x60008);
	writel(((h - 1U) << 16) | (w - 1U), marie_dss_base + 0x6000c);
	writel(0x00010001U, marie_dss_base + 0x60010);
	writel((h - 1U) << 16, marie_dss_base + 0x601a0);

	/* Disable unused OVL0 layers (count..5) */
	for (i = count; i < 6; i++)
		writel(0, marie_dss_base + 0x60034 + i * 0x3c);

	/* Program each active plane in zpos order */
	{
		u32 used_mask = 0;

		for (i = 0; i < count; i++) {
			const struct marie_dss_rch *rch = &marie_dss_rchs[active[i].slot];

			used_mask |= BIT(active[i].slot);
			marie_dss_program_rch(rch, active[i].st, active[i].paddr, i);
			chn_ov_sel &= ~(0xfU << ((i + 1U) * 4U));
			chn_ov_sel |= ((u32)rch->rch_id << ((i + 1U) * 4U));
		}
		/* Cleanly disable unused RCH channels */
		for (i = 0; i < MARIE_NUM_PLANES; i++) {
			if (used_mask & BIT(i))
				continue;
			writel(0, marie_dss_base + marie_dss_rchs[i].dma_off + 0xd4);
			writel(0, marie_dss_base + marie_dss_rchs[i].ov_oen_off);
			writel(0, marie_dss_base + marie_dss_rchs[i].mutex_off);
			writel(1, marie_dss_base + marie_dss_rchs[i].flush_off);
		}
	}

	writel(chn_ov_sel, marie_dss_base + 0x10180); /* MCTL_RCH_OV0_SEL */
	writel(1, marie_dss_base + 0x10818);          /* MCTL_CTL_MUTEX_OV */
	writel(1, marie_dss_base + 0x10128);          /* MCTL_OV0_FLUSH_EN */
	dsb(st);
	writel(0, marie_dss_base + 0x10804);          /* MCTL_CTL_MUTEX unlock */

	marie_ovl_active = true;
	spin_unlock_irqrestore(&marie_dss_lock, dflags);
	drm_dev_exit(idx);
}

static int marie_simpledrm_begin_fb_access(struct drm_plane *plane,
					   struct drm_plane_state *new_plane_state)
{
	if (marie_get_plane_paddr(new_plane_state->fb))
		return 0;
	return drm_gem_begin_shadow_fb_access(plane, new_plane_state);
}

static void marie_simpledrm_end_fb_access(struct drm_plane *plane,
					  struct drm_plane_state *old_plane_state)
{
	if (marie_get_plane_paddr(old_plane_state->fb))
		return;
	drm_gem_end_shadow_fb_access(plane, old_plane_state);
}

static int marie_overlay_plane_atomic_check(struct drm_plane *plane,
					    struct drm_atomic_state *state)
{
	struct drm_plane_state *new_st = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_st = NULL;
	struct simpledrm_device *sdev = simpledrm_device_of_dev(plane->dev);
	int ret;

	if (new_st->crtc)
		crtc_st = drm_atomic_get_new_crtc_state(state, new_st->crtc);

	ret = drm_atomic_helper_check_plane_state(new_st, crtc_st,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
	if (ret)
		return ret;
	if (!new_st->visible)
		return 0;
	if (!marie_plane_can_hw_scanout(sdev, new_st))
		return -EINVAL;
	return 0;
}

static void marie_overlay_plane_atomic_update(struct drm_plane *plane,
					      struct drm_atomic_state *state)
{
}

static void marie_overlay_plane_atomic_disable(struct drm_plane *plane,
					       struct drm_atomic_state *state)
{
}

static const struct drm_plane_helper_funcs marie_overlay_plane_helper_funcs = {
	.atomic_check = marie_overlay_plane_atomic_check,
	.atomic_update = marie_overlay_plane_atomic_update,
	.atomic_disable = marie_overlay_plane_atomic_disable,
};

static const struct drm_plane_funcs marie_overlay_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static const uint32_t marie_overlay_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
};
#endif

static int simpledrm_primary_plane_helper_atomic_check(struct drm_plane *plane,
						       struct drm_atomic_state *state)
{
	struct drm_plane_state *new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *new_shadow_plane_state =
		to_drm_shadow_plane_state(new_plane_state);
	struct drm_framebuffer *new_fb = new_plane_state->fb;
	struct drm_crtc *new_crtc = new_plane_state->crtc;
	struct drm_crtc_state *new_crtc_state = NULL;
	struct drm_device *dev = plane->dev;
	struct simpledrm_device *sdev = simpledrm_device_of_dev(dev);
	int ret;

	if (new_crtc)
		new_crtc_state = drm_atomic_get_new_crtc_state(state, new_crtc);

	ret = drm_atomic_helper_check_plane_state(new_plane_state, new_crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
#ifdef CONFIG_ARM64
						  marie_dss_tribuf, marie_dss_tribuf);
#else
						  false, false);
#endif
	if (ret)
		return ret;
	else if (!new_plane_state->visible)
		return 0;

#ifdef CONFIG_ARM64
	if (marie_plane_can_hw_scanout(sdev, new_plane_state))
		return 0;
	if (new_plane_state->dst.x1 != 0 || new_plane_state->dst.y1 != 0 ||
	    drm_rect_width(&new_plane_state->dst) != sdev->mode.hdisplay ||
	    drm_rect_height(&new_plane_state->dst) != sdev->mode.vdisplay)
		return -EINVAL;
#endif
	if (new_fb->format != sdev->format) {
		void *buf;

		/* format conversion necessary; reserve buffer */
		buf = drm_format_conv_state_reserve(&new_shadow_plane_state->fmtcnv_state,
						    sdev->pitch, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	return 0;
}

static void simpledrm_primary_plane_helper_atomic_update(struct drm_plane *plane,
							 struct drm_atomic_state *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_plane_state = to_drm_shadow_plane_state(plane_state);
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_device *dev = plane->dev;
	struct simpledrm_device *sdev = simpledrm_device_of_dev(dev);
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect damage;
	int ret, idx;

#ifdef CONFIG_ARM64
	if (marie_plane_can_hw_scanout(sdev, plane_state))
		return;
#endif

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		return;

	if (!drm_dev_enter(dev, &idx))
		goto out_drm_gem_fb_end_cpu_access;

	drm_atomic_helper_damage_iter_init(&iter, old_plane_state, plane_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		struct drm_rect dst_clip = plane_state->dst;
		struct iosys_map dst = sdev->screen_base;

		if (!drm_rect_intersect(&dst_clip, &damage))
			continue;

		iosys_map_incr(&dst, drm_fb_clip_offset(sdev->pitch, sdev->format, &dst_clip));
#ifdef CONFIG_ARM64
		{
			unsigned int marie_flip_idx = 0;
			bool marie_do_flip = false;
#endif
		if (sdev->format->format == DRM_FORMAT_XRGB8888 &&
		    (fb->format->format == DRM_FORMAT_ABGR8888 ||
		     fb->format->format == DRM_FORMAT_XBGR8888 ||
		     fb->format->format == DRM_FORMAT_ARGB8888 ||
		     fb->format->format == DRM_FORMAT_XRGB8888) &&
		    !dst.is_iomem && !shadow_plane_state->data[0].is_iomem) {
			bool is_bgr = (fb->format->format == DRM_FORMAT_ABGR8888 ||
				       fb->format->format == DRM_FORMAT_XBGR8888);
			unsigned int y, h = drm_rect_height(&damage);
			unsigned int w = drm_rect_width(&damage);
			const u8 *src_base = (const u8 *)shadow_plane_state->data[0].vaddr +
					     fb->offsets[0] + damage.y1 * fb->pitches[0] + damage.x1 * 4;
			bool do_flip = marie_dss_tribuf && (w == sdev->mode.hdisplay && h == sdev->mode.vdisplay);
			unsigned int target_idx = 0;
			u8 *dst_base;

			if (marie_dss_tribuf) {
				unsigned long dflags;
				unsigned int f_idx, q_idx;

				spin_lock_irqsave(&marie_dss_lock, dflags);
				f_idx = marie_front_idx;
				q_idx = marie_queued_idx;
				spin_unlock_irqrestore(&marie_dss_lock, dflags);
				if (do_flip) {
					for (target_idx = 0; target_idx < 3; target_idx++) {
						if (target_idx != f_idx && target_idx != q_idx)
							break;
					}
					marie_flip_idx = target_idx;
					marie_do_flip = true;
					dst_base = (u8 *)marie_fb_buf[target_idx];
				} else {
					target_idx = q_idx;
					dst_base = (u8 *)marie_fb_buf[target_idx] +
						   drm_fb_clip_offset(sdev->pitch, sdev->format, &dst_clip);
				}
			} else {
				dst_base = (u8 *)dst.vaddr;
			}
#ifdef CONFIG_ARM64
			if (may_use_simd()) {
				for (y = 0; y < h; ) {
					unsigned int end = min(y + 128U, h);

					kernel_neon_begin();
					if (!is_bgr) {
						for (; y < end; y++)
							marie_neon_copy_row(dst_base + y * sdev->pitch,
									    src_base + y * fb->pitches[0], w);
					} else {
						for (; y < end; y++)
							marie_neon_rb_swap_row(dst_base + y * sdev->pitch,
									       src_base + y * fb->pitches[0], w);
					}
					kernel_neon_end();
				}
			} else
#endif
			if (!is_bgr) {
				for (y = 0; y < h; y++)
					memcpy(dst_base + y * sdev->pitch, src_base + y * fb->pitches[0], w * 4);
			} else {
				for (y = 0; y < h; y++) {
					const u64 *sp64 = (const u64 *)(src_base + y * fb->pitches[0]);
					u64 *dp64 = (u64 *)(dst_base + y * sdev->pitch);
					unsigned int pairs = w >> 1;

					while (pairs--) {
						u64 p = *sp64++;
						*dp64++ = (p & 0xff00ff00ff00ff00ULL) |
							  ((p & 0x00ff000000ff0000ULL) >> 16) |
							  ((p & 0x000000ff000000ffULL) << 16);
					}
					if (w & 1) {
						u32 p = *(const u32 *)sp64;
						*(u32 *)dp64 = (p & 0xff00ff00U) |
							       ((p & 0x00ff0000U) >> 16) |
							       ((p & 0x000000ffU) << 16);
					}
				}
			}
		} else if (sdev->format->format == DRM_FORMAT_XRGB8888 &&
			   fb->format->format == DRM_FORMAT_RGB565 &&
			   !dst.is_iomem && !shadow_plane_state->data[0].is_iomem) {
			unsigned int y, x, h = drm_rect_height(&damage);
			unsigned int w = drm_rect_width(&damage);
			const u8 *src_base = (const u8 *)shadow_plane_state->data[0].vaddr +
					     fb->offsets[0] + damage.y1 * fb->pitches[0] + damage.x1 * 2;
			bool do_flip = marie_dss_tribuf &&
				       (w == sdev->mode.hdisplay && h == sdev->mode.vdisplay);
			unsigned int target_idx = 0;
			u8 *dst_base;

			if (marie_dss_tribuf) {
				unsigned long dflags;
				unsigned int f_idx, q_idx;

				spin_lock_irqsave(&marie_dss_lock, dflags);
				f_idx = marie_front_idx;
				q_idx = marie_queued_idx;
				spin_unlock_irqrestore(&marie_dss_lock, dflags);
				if (do_flip) {
					for (target_idx = 0; target_idx < 3; target_idx++) {
						if (target_idx != f_idx && target_idx != q_idx)
							break;
					}
					marie_flip_idx = target_idx;
					marie_do_flip = true;
					dst_base = (u8 *)marie_fb_buf[target_idx];
				} else {
					target_idx = q_idx;
					dst_base = (u8 *)marie_fb_buf[target_idx] +
						   drm_fb_clip_offset(sdev->pitch, sdev->format, &dst_clip);
				}
			} else {
				dst_base = (u8 *)dst.vaddr;
			}

			for (y = 0; y < h; y++) {
				const u16 *sp16 = (const u16 *)(src_base + y * fb->pitches[0]);
				u32 *dp32 = (u32 *)(dst_base + y * sdev->pitch);

				for (x = 0; x < w; x++) {
					u16 p = sp16[x];
					u32 r = (p >> 11) & 0x1f;
					u32 g = (p >> 5) & 0x3f;
					u32 b = p & 0x1f;

					r = (r << 3) | (r >> 2);
					g = (g << 2) | (g >> 4);
					b = (b << 3) | (b >> 2);
					dp32[x] = 0xff000000U | (r << 16) | (g << 8) | b;
				}
			}
		} else if (sdev->format->format == DRM_FORMAT_XRGB8888 &&
			   (fb->format->format == DRM_FORMAT_ABGR8888 ||
			    fb->format->format == DRM_FORMAT_XBGR8888)) {
			drm_fb_xrgb8888_to_abgr8888(&dst, &sdev->pitch, shadow_plane_state->data,
						    fb, &damage, &shadow_plane_state->fmtcnv_state);
		} else if (sdev->format->format == DRM_FORMAT_XRGB8888 &&
			   fb->format->format == DRM_FORMAT_ARGB8888) {
			drm_fb_memcpy(&dst, &sdev->pitch, shadow_plane_state->data, fb, &damage);
		} else {
			drm_fb_blit(&dst, &sdev->pitch, sdev->format->format, shadow_plane_state->data,
				    fb, &damage, &shadow_plane_state->fmtcnv_state);
		}
#ifdef CONFIG_ARM64
		if (!sdev->screen_base.is_iomem) {
			if (marie_fb_is_wc) {
				dsb(st);
				if (marie_do_flip) {
					unsigned long dflags;

					spin_lock_irqsave(&marie_dss_lock, dflags);
					writel(1, marie_dss_base + 0x10804);
					writel(marie_fb_phys[marie_flip_idx], marie_dss_base + marie_dss_dma_off + 0x60);
					if (marie_dss_default_stride)
						writel(marie_dss_default_stride, marie_dss_base + marie_dss_dma_off + 0x64);
					writel(6U << 1, marie_dss_base + marie_dss_dma_off + 0x10c);
					writel(1, marie_dss_base + marie_dss_flush_off);
					writel(1, marie_dss_base + 0x10128);
					dsb(st);
					writel(0, marie_dss_base + 0x10804);
					marie_queued_idx = marie_flip_idx;
					spin_unlock_irqrestore(&marie_dss_lock, dflags);
				}
			} else {
				unsigned long base = (unsigned long)sdev->screen_base.vaddr;
				unsigned long start = base + (unsigned long)dst_clip.y1 * sdev->pitch;
				unsigned long len = (unsigned long)drm_rect_height(&dst_clip) * sdev->pitch;

				dcache_clean_poc(start, start + len);
			}
		}
		}
#endif
	}

	drm_dev_exit(idx);
out_drm_gem_fb_end_cpu_access:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
}

static void simpledrm_primary_plane_helper_atomic_disable(struct drm_plane *plane,
							  struct drm_atomic_state *state)
{
	struct drm_device *dev = plane->dev;
	struct simpledrm_device *sdev = simpledrm_device_of_dev(dev);
	int idx;

	if (!drm_dev_enter(dev, &idx))
		return;

	/* Clear screen to black if disabled */
	iosys_map_memset(&sdev->screen_base, 0, 0, sdev->pitch * sdev->mode.vdisplay);
#ifdef CONFIG_ARM64
	if (marie_is_charger_mode())
		marie_lm36274_set_brightness(0);
	if (!sdev->screen_base.is_iomem) {
		unsigned long start = (unsigned long)sdev->screen_base.vaddr;

		if (marie_fb_is_wc) {
			dsb(st);
			if (marie_dss_tribuf && marie_fb_phys[0]) {
				unsigned long dflags;

				spin_lock_irqsave(&marie_dss_lock, dflags);
				writel(1, marie_dss_base + 0x10804);
				writel(marie_fb_phys[0], marie_dss_base + marie_dss_dma_off + 0x60);
				if (marie_dss_default_stride)
					writel(marie_dss_default_stride, marie_dss_base + marie_dss_dma_off + 0x64);
				writel(6U << 1, marie_dss_base + marie_dss_dma_off + 0x10c);
				writel(1, marie_dss_base + marie_dss_flush_off);
				writel(1, marie_dss_base + 0x10128);
				dsb(st);
				writel(0, marie_dss_base + 0x10804);
				marie_queued_idx = 0;
				spin_unlock_irqrestore(&marie_dss_lock, dflags);
			}
		} else {
			dcache_clean_poc(start, start + (unsigned long)sdev->pitch * sdev->mode.vdisplay);
		}
	}
#endif

	drm_dev_exit(idx);
}

static int simpledrm_primary_plane_helper_get_scanout_buffer(struct drm_plane *plane,
							     struct drm_scanout_buffer *sb)
{
	struct simpledrm_device *sdev = simpledrm_device_of_dev(plane->dev);

	sb->width = sdev->mode.hdisplay;
	sb->height = sdev->mode.vdisplay;
	sb->format = sdev->format;
	sb->pitch[0] = sdev->pitch;
	sb->map[0] = sdev->screen_base;

	return 0;
}

static const struct drm_plane_helper_funcs simpledrm_primary_plane_helper_funcs = {
#ifdef CONFIG_ARM64
	.begin_fb_access = marie_simpledrm_begin_fb_access,
	.end_fb_access = marie_simpledrm_end_fb_access,
#else
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
#endif
	.atomic_check = simpledrm_primary_plane_helper_atomic_check,
	.atomic_update = simpledrm_primary_plane_helper_atomic_update,
	.atomic_disable = simpledrm_primary_plane_helper_atomic_disable,
	.get_scanout_buffer = simpledrm_primary_plane_helper_get_scanout_buffer,
};

static const struct drm_plane_funcs simpledrm_primary_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static enum drm_mode_status simpledrm_crtc_helper_mode_valid(struct drm_crtc *crtc,
							     const struct drm_display_mode *mode)
{
	struct simpledrm_device *sdev = simpledrm_device_of_dev(crtc->dev);

	return drm_crtc_helper_mode_valid_fixed(crtc, mode, &sdev->mode);
}

/*
 * The CRTC is always enabled. Screen updates are performed by
 * the primary plane's atomic_update function. Disabling clears
 * the screen in the primary plane's atomic_disable function.
 */
static const struct drm_crtc_helper_funcs simpledrm_crtc_helper_funcs = {
	.mode_valid = simpledrm_crtc_helper_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
#ifdef CONFIG_ARM64
	.atomic_enable = marie_simpledrm_crtc_atomic_enable,
	.atomic_disable = marie_simpledrm_crtc_atomic_disable,
	.atomic_flush = marie_simpledrm_crtc_atomic_flush,
#endif
};

static const struct drm_crtc_funcs simpledrm_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
#ifdef CONFIG_ARM64
	.enable_vblank = marie_simpledrm_enable_vblank,
	.disable_vblank = marie_simpledrm_disable_vblank,
#endif
};

static const struct drm_encoder_funcs simpledrm_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int simpledrm_connector_helper_get_modes(struct drm_connector *connector)
{
	struct simpledrm_device *sdev = simpledrm_device_of_dev(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &sdev->mode);
}

static const struct drm_connector_helper_funcs simpledrm_connector_helper_funcs = {
	.get_modes = simpledrm_connector_helper_get_modes,
};

static const struct drm_connector_funcs simpledrm_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs simpledrm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/*
 * Init / Cleanup
 */

static struct drm_display_mode simpledrm_mode(unsigned int width,
					      unsigned int height,
					      unsigned int width_mm,
					      unsigned int height_mm)
{
	const struct drm_display_mode mode = {
		DRM_MODE_INIT(60, width, height, width_mm, height_mm)
	};

	return mode;
}


static inline u32 marie_lerp_rgb(u32 c0, u32 c1, unsigned int num, unsigned int den)
{
	u32 r0 = (c0 >> 16) & 0xff, g0 = (c0 >> 8) & 0xff, b0 = c0 & 0xff;
	u32 r1 = (c1 >> 16) & 0xff, g1 = (c1 >> 8) & 0xff, b1 = c1 & 0xff;
	u32 r = den ? (r0 * (den - num) + r1 * num) / den : r0;
	u32 g = den ? (g0 * (den - num) + g1 * num) / den : g0;
	u32 b = den ? (b0 * (den - num) + b1 * num) / den : b0;

	return 0xff000000U | (r << 16) | (g << 8) | b;
}

static void marie_draw_banner_line(u8 *fb, unsigned int width, unsigned int height,
				   unsigned int pitch, const struct font_desc *font,
				   const char *text, unsigned int y0,
				   u32 c_start, u32 c_end)
{
	const unsigned int scale = 2;
	const unsigned int gw = 8 * scale;
	const unsigned int adv = gw + 2;
	unsigned int len = strlen(text);
	unsigned int total_w = len ? (len * adv - 2) : 0;
	unsigned int x0 = (width > total_w) ? ((width - total_w) / 2) : 0;
	unsigned int i, row, col, sy, sx;

	for (i = 0; i < len; i++) {
		unsigned char ch = (unsigned char)text[i];
		const u8 *glyph = (const u8 *)font->data + ((unsigned int)ch * 16U);
		unsigned int gx = x0 + i * adv;

		for (row = 0; row < 16; row++) {
			u8 bits = glyph[row];

			if (!bits)
				continue;
			for (col = 0; col < 8; col++) {
				u32 color;

				if (!(bits & (0x80U >> col)))
					continue;
				color = marie_lerp_rgb(c_start, c_end,
						       i * adv + col * scale,
						       total_w ? total_w : 1);
				for (sy = 0; sy < scale; sy++) {
					unsigned int py = y0 + row * scale + sy;

					if (py >= height)
						continue;
					for (sx = 0; sx < scale; sx++) {
						unsigned int px = gx + col * scale + sx;

						if (px + 2 < width && py + 2 < height) {
							u32 *sp = (u32 *)(fb + (py + 2) * pitch) + (px + 2);
							*sp = 0xff050811U;
						}
						if (px < width) {
							u32 *dp = (u32 *)(fb + py * pitch) + px;
							*dp = color;
						}
					}
				}
			}
		}
	}
}

/*
 * Render kernel boot confirmation banner below the top-center waterdrop camera
 * cutout (118x81 px at x=481..599, y=0..81 on 1080x2312 marie panel).
 */
static void marie_draw_unlock_banner(void *screen_base, unsigned int width,
				     unsigned int height, unsigned int pitch)
{
	const char *line1 = "Kirin 710 Kernel " UTS_RELEASE;
	const char *line2 = "Copyright apkreader 2026";
	const struct font_desc *font;
	unsigned int max_len, card_w, card_h, bx0, bx1, by0, by1, y, x;
	const unsigned int radius = 22;
	u8 *fb = (u8 *)screen_base;

	if (!fb || width < 720 || height < 400)
		return;

	font = find_font("VGA8x16");
	if (!font || !font->data)
		return;

	max_len = max(strlen(line1), strlen(line2));
	card_w = min(width - 64U, (unsigned int)(max_len * 18U + 72U));
	card_h = 114U;
	bx0 = (width - card_w) / 2U;
	bx1 = bx0 + card_w;
	by0 = 110U; /* 29 px clear below the 81 px waterdrop camera notch */
	by1 = by0 + card_h;

	for (y = by0; y < by1 && y < height; y++) {
		u32 *rowp = (u32 *)(fb + y * pitch);
		int dy = 0;

		if (y < by0 + radius)
			dy = (int)(by0 + radius) - (int)y;
		else if (y >= by1 - radius)
			dy = (int)y - (int)(by1 - radius - 1);

		for (x = bx0; x < bx1 && x < width; x++) {
			int dx = 0;
			int d2;

			if (x < bx0 + radius)
				dx = (int)(bx0 + radius) - (int)x;
			else if (x >= bx1 - radius)
				dx = (int)x - (int)(bx1 - radius - 1);

			d2 = dx * dx + dy * dy;
			if ((dx || dy) && d2 > (int)(radius * radius))
				continue;

			if (((dx || dy) && d2 >= (int)((radius - 2) * (radius - 2))) ||
			    (!dx && !dy && (y < by0 + 2 || y >= by1 - 2 || x < bx0 + 2 || x >= bx1 - 2))) {
				rowp[x] = marie_lerp_rgb(0x0038bdf8U, 0x00a78bfaU, x - bx0, card_w);
			} else {
				u32 old = rowp[x];
				u32 r = (((old >> 16) & 0xff) + 15U * 7U) >> 3;
				u32 g = (((old >> 8) & 0xff) + 23U * 7U) >> 3;
				u32 b = ((old & 0xff) + 42U * 7U) >> 3;

				rowp[x] = 0xff000000U | (r << 16) | (g << 8) | b;
			}
		}
	}

	marie_draw_banner_line(fb, width, height, pitch, font, line1,
			       by0 + 18U, 0x0038bdf8U, 0x0034d399U);
	marie_draw_banner_line(fb, width, height, pitch, font, line2,
			       by0 + 64U, 0x00fbbf24U, 0x00fb923cU);

	if (marie_fb_is_wc) {
		dsb(st);
	} else {
		unsigned long s0 = (unsigned long)fb + (unsigned long)by0 * pitch;
		unsigned long s1 = (unsigned long)fb + (unsigned long)min(height, by1 + 4U) * pitch;

		dcache_clean_poc(s0, s1);
	}
}

static struct simpledrm_device *simpledrm_device_create(struct drm_driver *drv,
							struct platform_device *pdev)
{
	const struct simplefb_platform_data *pd = dev_get_platdata(&pdev->dev);
	struct device_node *of_node = pdev->dev.of_node;
	struct simpledrm_device *sdev;
	struct drm_device *dev;
	int width, height, stride;
	int width_mm = 0, height_mm = 0;
	struct device_node *panel_node;
	const struct drm_format_info *format;
	struct resource *res, *mem = NULL;
	struct drm_plane *primary_plane;
	struct drm_crtc *crtc;
	struct drm_encoder *encoder;
	struct drm_connector *connector;
	unsigned long max_width, max_height;
	size_t nformats;
	int ret;

	sdev = devm_drm_dev_alloc(&pdev->dev, drv, struct simpledrm_device, dev);
	if (IS_ERR(sdev))
		return ERR_CAST(sdev);
	dev = &sdev->dev;
	platform_set_drvdata(pdev, sdev);

	/*
	 * Hardware settings
	 */

	ret = simpledrm_device_init_clocks(sdev);
	if (ret)
		return ERR_PTR(ret);
	ret = simpledrm_device_init_regulators(sdev);
	if (ret)
		return ERR_PTR(ret);
	ret = simpledrm_device_attach_genpd(sdev);
	if (ret)
		return ERR_PTR(ret);

	if (pd) {
		width = simplefb_get_width_pd(dev, pd);
		if (width < 0)
			return ERR_PTR(width);
		height = simplefb_get_height_pd(dev, pd);
		if (height < 0)
			return ERR_PTR(height);
		stride = simplefb_get_stride_pd(dev, pd);
		if (stride < 0)
			return ERR_PTR(stride);
		format = simplefb_get_format_pd(dev, pd);
		if (IS_ERR(format))
			return ERR_CAST(format);
	} else if (of_node) {
		width = simplefb_get_width_of(dev, of_node);
		if (width < 0)
			return ERR_PTR(width);
		height = simplefb_get_height_of(dev, of_node);
		if (height < 0)
			return ERR_PTR(height);
		stride = simplefb_get_stride_of(dev, of_node);
		if (stride < 0)
			return ERR_PTR(stride);
		format = simplefb_get_format_of(dev, of_node);
		if (IS_ERR(format))
			return ERR_CAST(format);
		mem = simplefb_get_memory_of(dev, of_node);
		if (IS_ERR(mem))
			return ERR_CAST(mem);
		panel_node = of_parse_phandle(of_node, "panel", 0);
		if (panel_node) {
			simplefb_read_u32_of(dev, panel_node, "width-mm", &width_mm);
			simplefb_read_u32_of(dev, panel_node, "height-mm", &height_mm);
			of_node_put(panel_node);
		}
	} else {
		drm_err(dev, "no simplefb configuration found\n");
		return ERR_PTR(-ENODEV);
	}
	if (!stride) {
		stride = drm_format_info_min_pitch(format, 0, width);
		if (drm_WARN_ON(dev, !stride))
			return ERR_PTR(-EINVAL);
	}

	/*
	 * Assume a monitor resolution of 96 dpi if physical dimensions
	 * are not specified to get a somewhat reasonable screen size.
	 */
	if (!width_mm)
		width_mm = DRM_MODE_RES_MM(width, 96ul);
	if (!height_mm)
		height_mm = DRM_MODE_RES_MM(height, 96ul);

	sdev->mode = simpledrm_mode(width, height, width_mm, height_mm);
	sdev->format = format;
	sdev->pitch = stride;

	drm_dbg(dev, "display mode={" DRM_MODE_FMT "}\n", DRM_MODE_ARG(&sdev->mode));
	drm_dbg(dev, "framebuffer format=%p4cc, size=%dx%d, stride=%d byte\n",
		&format->format, width, height, stride);

	/*
	 * Memory management
	 */

	if (!mem) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (res && page_is_ram(PFN_DOWN(res->start)))
			mem = res;
	}

	if (mem) {
		void *screen_base;

		ret = devm_aperture_acquire_from_firmware(dev, mem->start, resource_size(mem));
		if (ret) {
			drm_err(dev, "could not acquire memory range %pr: %d\n", mem, ret);
			return ERR_PTR(ret);
		}

		drm_dbg(dev, "using system memory framebuffer at %pr\n", mem);

#ifdef CONFIG_ARM64
		if (page_is_ram(PFN_DOWN(mem->start))) {
			unsigned long npages = PAGE_ALIGN(resource_size(mem)) >> PAGE_SHIFT;
			struct page **pages = kvcalloc(npages, sizeof(*pages), GFP_KERNEL);
			unsigned long pfn = PFN_DOWN(mem->start);
			unsigned long i;

			screen_base = NULL;
			if (pages) {
				for (i = 0; i < npages; i++)
					pages[i] = pfn_to_page(pfn + i);
				dcache_clean_poc((unsigned long)phys_to_virt(mem->start),
						 (unsigned long)phys_to_virt(mem->start) + (npages << PAGE_SHIFT));
				screen_base = vmap(pages, npages, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
				kvfree(pages);
				if (screen_base) {
					unsigned int bi;

					marie_fb_is_wc = true;
					marie_fb_buf[0] = screen_base;
					for (bi = 1; bi < 3; bi++) {
						phys_addr_t bphys = mem->start + (phys_addr_t)bi * 0x00a00000UL;
						unsigned long bpfn = PFN_DOWN(bphys);
						struct page **bpages = kvcalloc(npages, sizeof(*bpages), GFP_KERNEL);

						if (bpages) {
							for (i = 0; i < npages; i++)
								bpages[i] = pfn_to_page(bpfn + i);
							dcache_clean_poc((unsigned long)phys_to_virt(bphys),
									 (unsigned long)phys_to_virt(bphys) + (npages << PAGE_SHIFT));
							marie_fb_buf[bi] = vmap(bpages, npages, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
							kvfree(bpages);
						}
					}
					marie_dss_init((u32)mem->start,
						       (u32)(mem->start + 0x00a00000UL),
						       (u32)(mem->start + 0x01400000UL));
				}
			}
			if (!screen_base)
				screen_base = devm_memremap(dev->dev, mem->start, resource_size(mem), MEMREMAP_WB);
		} else {
			screen_base = devm_memremap(dev->dev, mem->start, resource_size(mem), MEMREMAP_WC);
		}
#else
		screen_base = devm_memremap(dev->dev, mem->start, resource_size(mem), MEMREMAP_WC);
#endif
		if (IS_ERR(screen_base))
			return screen_base;

		iosys_map_set_vaddr(&sdev->screen_base, screen_base);
#ifdef CONFIG_ARM64
		if (!marie_is_charger_mode() && format->format == DRM_FORMAT_XRGB8888)
			marie_draw_unlock_banner(screen_base, width, height, stride);
#endif
	} else {
		void __iomem *screen_base;

		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (!res)
			return ERR_PTR(-EINVAL);

		ret = devm_aperture_acquire_from_firmware(dev, res->start, resource_size(res));
		if (ret) {
			drm_err(dev, "could not acquire memory range %pr: %d\n", res, ret);
			return ERR_PTR(ret);
		}

		drm_dbg(dev, "using I/O memory framebuffer at %pr\n", res);

		mem = devm_request_mem_region(&pdev->dev, res->start, resource_size(res),
					      drv->name);
		if (!mem) {
			/*
			 * We cannot make this fatal. Sometimes this comes from magic
			 * spaces our resource handlers simply don't know about. Use
			 * the I/O-memory resource as-is and try to map that instead.
			 */
			drm_warn(dev, "could not acquire memory region %pr\n", res);
			mem = res;
		}

		screen_base = devm_ioremap_wc(&pdev->dev, mem->start, resource_size(mem));
		if (!screen_base)
			return ERR_PTR(-ENOMEM);

		iosys_map_set_vaddr_iomem(&sdev->screen_base, screen_base);
	}

	/*
	 * Modesetting
	 */

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ERR_PTR(ret);

	max_width = max_t(unsigned long, width, DRM_SHADOW_PLANE_MAX_WIDTH);
	max_height = max_t(unsigned long, height, DRM_SHADOW_PLANE_MAX_HEIGHT);

#ifdef CONFIG_ARM64
	dev->mode_config.min_width = marie_dss_tribuf ? 1 : width;
	dev->mode_config.max_width = max_width;
	dev->mode_config.min_height = marie_dss_tribuf ? 1 : height;
	dev->mode_config.max_height = max_height;
#else
	dev->mode_config.min_width = width;
	dev->mode_config.max_width = max_width;
	dev->mode_config.min_height = height;
	dev->mode_config.max_height = max_height;
#endif
	dev->mode_config.preferred_depth = format->depth;
	dev->mode_config.funcs = &simpledrm_mode_config_funcs;

	/* Primary plane */

	nformats = drm_fb_build_fourcc_list(dev, &format->format, 1,
					    sdev->formats, ARRAY_SIZE(sdev->formats));
	if (format->format == DRM_FORMAT_XRGB8888 && nformats + 4 <= ARRAY_SIZE(sdev->formats)) {
		sdev->formats[nformats++] = DRM_FORMAT_ARGB8888;
		sdev->formats[nformats++] = DRM_FORMAT_XBGR8888;
		sdev->formats[nformats++] = DRM_FORMAT_ABGR8888;
		sdev->formats[nformats++] = DRM_FORMAT_RGB565;
	}

	primary_plane = &sdev->primary_plane;
	ret = drm_universal_plane_init(dev, primary_plane, 0, &simpledrm_primary_plane_funcs,
				       sdev->formats, nformats,
				       simpledrm_primary_plane_format_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ERR_PTR(ret);
	drm_plane_helper_add(primary_plane, &simpledrm_primary_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(primary_plane);
#ifdef CONFIG_ARM64
	if (marie_dss_tribuf) {
		drm_plane_create_zpos_property(primary_plane, 0, 0, MARIE_NUM_PLANES - 1);
		drm_plane_create_alpha_property(primary_plane);
		drm_plane_create_blend_mode_property(primary_plane,
						     BIT(DRM_MODE_BLEND_PIXEL_NONE) |
						     BIT(DRM_MODE_BLEND_PREMULTI) |
						     BIT(DRM_MODE_BLEND_COVERAGE));
	}
#endif

	/* CRTC */

	crtc = &sdev->crtc;
	ret = drm_crtc_init_with_planes(dev, crtc, primary_plane, NULL,
					&simpledrm_crtc_funcs, NULL);
	if (ret)
		return ERR_PTR(ret);
	drm_crtc_helper_add(crtc, &simpledrm_crtc_helper_funcs);

#ifdef CONFIG_ARM64
	if (marie_dss_tribuf) {
		unsigned int oi;

		dev->mode_config.normalize_zpos = true;
		for (oi = 0; oi < MARIE_NUM_OVERLAYS; oi++) {
			struct drm_plane *ovl = &sdev->overlay_planes[oi];

			ret = drm_universal_plane_init(dev, ovl, drm_crtc_mask(crtc),
						       &marie_overlay_plane_funcs,
						       marie_overlay_formats,
						       ARRAY_SIZE(marie_overlay_formats),
						       simpledrm_primary_plane_format_modifiers,
						       DRM_PLANE_TYPE_OVERLAY,
						       "DSS-%s",
						       marie_dss_rchs[oi + 1].name);
			if (ret)
				return ERR_PTR(ret);
			drm_plane_helper_add(ovl, &marie_overlay_plane_helper_funcs);
			drm_plane_create_zpos_property(ovl, oi + 1, 0, MARIE_NUM_PLANES - 1);
			drm_plane_create_alpha_property(ovl);
			drm_plane_create_blend_mode_property(ovl,
							     BIT(DRM_MODE_BLEND_PIXEL_NONE) |
							     BIT(DRM_MODE_BLEND_PREMULTI) |
							     BIT(DRM_MODE_BLEND_COVERAGE));
		}
		pr_info("kirin710-dss: registered %u hardware planes (D2 primary + D3/D0/D1 overlays)\n",
			MARIE_NUM_PLANES);
	}
#endif

	/* Encoder */

	encoder = &sdev->encoder;
	ret = drm_encoder_init(dev, encoder, &simpledrm_encoder_funcs,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret)
		return ERR_PTR(ret);
	encoder->possible_crtcs = drm_crtc_mask(crtc);

	/* Connector */

	connector = &sdev->connector;
	ret = drm_connector_init(dev, connector, &simpledrm_connector_funcs,
				 DRM_MODE_CONNECTOR_Unknown);
	if (ret)
		return ERR_PTR(ret);
	drm_connector_helper_add(connector, &simpledrm_connector_helper_funcs);
	drm_connector_set_panel_orientation_with_quirk(connector,
						       DRM_MODE_PANEL_ORIENTATION_UNKNOWN,
						       width, height);

	ret = drm_connector_attach_encoder(connector, encoder);
	if (ret)
		return ERR_PTR(ret);

#ifdef CONFIG_ARM64
	dev->mode_config.helper_private = &marie_simpledrm_mode_config_helper_funcs;
#endif
	drm_mode_config_reset(dev);
#ifdef CONFIG_ARM64
	{
		static const char * const cma_names[] = { "hisi_cma", "fastboot-cma-mem" };
		unsigned int ci;

		for (ci = 0; ci < ARRAY_SIZE(cma_names); ci++) {
			struct device_node *cma_np = of_find_node_by_name(NULL, cma_names[ci]);
			struct reserved_mem *rmem;

			if (!cma_np)
				continue;
			rmem = of_reserved_mem_lookup(cma_np);
			if (rmem && rmem->priv) {
				dev->dev->cma_area = rmem->priv;
				dma_coerce_mask_and_coherent(dev->dev, DMA_BIT_MASK(32));
				marie_cma_ready = true;
				pr_info("kirin710-dss: zero-copy CMA scanout bound to %s (%llu MiB)\n",
					cma_names[ci], (unsigned long long)rmem->size >> 20);
				of_node_put(cma_np);
				break;
			}
			of_node_put(cma_np);
		}
	}
	if (marie_dss_vsync_ready) {
		ret = drm_vblank_init(dev, 1);
		if (!ret)
			smp_store_release(&marie_drm_crtc, crtc);
	}
#endif

	return sdev;
}

/*
 * DRM driver
 */

DEFINE_DRM_GEM_FOPS(simpledrm_fops);

static struct drm_driver simpledrm_driver = {
#ifdef CONFIG_ARM64
	.gem_prime_import_sg_table = drm_gem_shmem_prime_import_sg_table,
	.dumb_create = marie_simpledrm_dumb_create,
	.dumb_map_offset = drm_gem_dumb_map_offset,
#else
	DRM_GEM_SHMEM_DRIVER_OPS,
#endif
	.name			= DRIVER_NAME,
	.desc			= DRIVER_DESC,
	.date			= DRIVER_DATE,
	.major			= DRIVER_MAJOR,
	.minor			= DRIVER_MINOR,
	.driver_features	= DRIVER_ATOMIC | DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER,
	.fops			= &simpledrm_fops,
};

/*
 * Platform driver
 */

static int simpledrm_probe(struct platform_device *pdev)
{
	struct simpledrm_device *sdev;
	struct drm_device *dev;
	unsigned int color_mode;
	int ret;

	sdev = simpledrm_device_create(&simpledrm_driver, pdev);
	if (IS_ERR(sdev))
		return PTR_ERR(sdev);
	dev = &sdev->dev;

	ret = drm_dev_register(dev, 0);
	if (ret)
		return ret;

	color_mode = drm_format_info_bpp(sdev->format, 0);
	if (color_mode == 16)
		color_mode = sdev->format->depth; // can be 15 or 16

#ifdef CONFIG_ARM64
	if (marie_is_charger_mode())
		drm_fbdev_shmem_setup(dev, color_mode);
#else
	drm_fbdev_shmem_setup(dev, color_mode);
#endif

	return 0;
}

static void simpledrm_remove(struct platform_device *pdev)
{
	struct simpledrm_device *sdev = platform_get_drvdata(pdev);
	struct drm_device *dev = &sdev->dev;

	drm_dev_unplug(dev);
}

static const struct of_device_id simpledrm_of_match_table[] = {
	{ .compatible = "simple-framebuffer", },
	{ },
};
MODULE_DEVICE_TABLE(of, simpledrm_of_match_table);

static struct platform_driver simpledrm_platform_driver = {
	.driver = {
		.name = "simple-framebuffer", /* connect to sysfb */
		.of_match_table = simpledrm_of_match_table,
	},
	.probe = simpledrm_probe,
	.remove_new = simpledrm_remove,
};

module_platform_driver(simpledrm_platform_driver);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL v2");
