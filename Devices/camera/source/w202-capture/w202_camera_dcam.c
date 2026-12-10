// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "w202_camera_dcam.h"
#include "w202_camera_video.h"

#define DCAM_COPY		0x2c
#define DCAM_INT_EN		0x34
#define DCAM_INT_CLEAR		0x38
#define DCAM_INT_RAW		0x3c
#define DCAM_INT2_EN		0x44
#define DCAM_INT2_CLEAR		0x48
#define DCAM_INT2_RAW		0x4c
#define DCAM_PATH_BUSY		0x64
#define DCAM_PATH_STOP		0x68
#define DCAM_MIPI_CFG		0x410
#define DCAM_MIPI_START		0x414
#define DCAM_MIPI_END		0x418
#define DCAM_MIPI_DT		0x41c
#define DCAM_FRAME_COUNT	0x448
#define DCAM_MIPI_ENABLE	BIT(0)
#define DCAM_MIPI_CONTINUOUS	BIT(2)
#define DCAM_MIPI_RAW10		0x2b41
#define DCAM_FRAME_EVENTS	GENMASK(3, 0)
#define DCAM_RAW_DONE		BIT(8)

#define DCAM_RAW_CFG		0x5810
#define DCAM_RAW_SIZE		0x5814
#define DCAM_RAW_ADDR		0x5820
#define DCAM_RAW_PITCH		GENMASK(30, 20)
#define DCAM_RAW_DIRECT		BIT(13)
#define DCAM_RAW_STORE		BIT(12)
#define DCAM_RAW_MODE		BIT(6)
#define DCAM_RAW_BYPASS		BIT(0)
#define DCAM_FORCE_COPY		0x15555
#define DCAM_RAW_AUTO_COPY	BIT(5)
#define DCAM_STOP_MASK		GENMASK(18, 0)
#define DCAM_BUSY_MASK		0x7ffb
#define DCAM_FRAME_TIMEOUT_US	200000
#define DCAM_STREAM_SLOTS	3

#define VAU_MMU_EN		0x04
#define VAU_TRANSLATE		BIT(0)
#define SNAPSHOT_FILL		0xad
#define DCAM_STORE_TAIL		16

#define DCAM_CSI_SEL		GENMASK(15, 13)
#define DCAM_CSI_CLK		BIT(5)
#define DCAM_SWITCH_BUSY	BIT(30)
#define DCAM_SWITCH_REQ		BIT(31)

static const char *const clock_names[] = {
	"dcam_blk_cfg_clk", "dcam_mtx_clk", "dcam_axi_clk", "dcam_clk",
	"dcam_blk_cfg_en", "dcam_tck_en", "dcam_mtx_en", "dcam_eb",
};

struct w202_dcam {
	struct platform_device *pdev;
	void __iomem *base;
	struct clk *clks[ARRAY_SIZE(clock_names)];
	struct regmap *reset, *sw;
	unsigned int enabled, route, id, csi, rst_offset, rst_mask;
	u32 events, events2, frames[4];
	unsigned int width, height, stride;
	void *pixels;
	dma_addr_t dma;
	size_t frame_size, slot_size, dma_size;
	u32 mipi_end, mipi_dt;
	unsigned int retired;
	u8 queued_at;
	bool continuous, primed;
	bool running, routed, armed, dma_quiet, mask_saved;
};

/* DCAM0 and DCAM1 are two register banks of the same DMA device. */
static unsigned int dma_users;
static u64 old_mask, old_coherent_mask;
static void *snapshot;
static size_t snapshot_size;

static ssize_t dcam_snapshot_read(struct file *file, char __user *buf,
				  size_t count, loff_t *pos)
{
	return simple_read_from_buffer(buf, count, pos, snapshot, snapshot_size);
}

static const struct file_operations snapshot_fops = {
	.owner = THIS_MODULE,
	.read = dcam_snapshot_read,
};

static struct miscdevice snapshot_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "w202-camera-raw",
	.fops = &snapshot_fops,
	.mode = 0400,
};

void w202_dcam_remove_snapshot(void)
{
	if (snapshot) {
		misc_deregister(&snapshot_dev);
		vfree(snapshot);
		snapshot = NULL;
	}
}

static int dcam_reset(struct w202_dcam *d)
{
	int ret;

	ret = regmap_update_bits(d->reset, d->rst_offset, d->rst_mask, d->rst_mask);
	if (ret)
		return ret;
	udelay(10);
	return regmap_update_bits(d->reset, d->rst_offset, d->rst_mask, 0);
}

static int dcam_halt(struct w202_dcam *d)
{
	int ret = 0, reset;
	u32 busy;

	if (!d->running && (!d->armed || d->dma_quiet))
		return 0;

	writel(0, d->base + DCAM_MIPI_CFG);
	if (d->armed) {
		writel(DCAM_STOP_MASK, d->base + DCAM_PATH_STOP);
		ret = readl_poll_timeout(d->base + DCAM_PATH_BUSY, busy,
					 !(busy & DCAM_BUSY_MASK), 50, 20000);
		if (ret)
			pr_err("DCAM%u stop timed out, busy=%#x\n", d->id, busy);
	}
	writel(U32_MAX, d->base + DCAM_INT_CLEAR);
	writel(U32_MAX, d->base + DCAM_INT2_CLEAR);
	reset = dcam_reset(d);
	if (reset)
		pr_err("DCAM%u reset after capture failed: %d\n", d->id, reset);
	d->dma_quiet = !ret || (!reset &&
			      !(readl(d->base + DCAM_PATH_BUSY) & DCAM_BUSY_MASK));
	d->running = false;
	return ret ?: reset;
}

static int dcam_route(struct w202_dcam *d, u32 sel, bool restore)
{
	unsigned int reg = d->id * 4;
	u32 value;
	int ret;

	ret = regmap_update_bits(d->sw, reg, DCAM_CSI_CLK | DCAM_SWITCH_REQ,
				 DCAM_CSI_CLK | DCAM_SWITCH_REQ);
	if (ret)
		return ret;
	usleep_range(1000, 1500);
	ret = regmap_update_bits(d->sw, reg, DCAM_CSI_SEL, sel);
	if (ret)
		return ret;
	ret = regmap_update_bits(d->sw, reg, DCAM_SWITCH_REQ, 0);
	if (ret)
		return ret;
	if (restore) {
		/* An idle destination can lack the clock needed to clear BUSY. */
		usleep_range(1000, 1500);
		return 0;
	}
	return regmap_read_poll_timeout(d->sw, reg, value,
					!(value & DCAM_SWITCH_BUSY), 100, 20000);
}

static void dcam_restore_route(struct w202_dcam *d)
{
	u32 fields = DCAM_CSI_CLK | DCAM_SWITCH_REQ;
	unsigned int reg = d->id * 4;
	u32 val = 0;
	int ret, flags, read;

	ret = dcam_route(d, d->route & DCAM_CSI_SEL, true);
	flags = regmap_update_bits(d->sw, reg, fields, d->route);
	read = regmap_read(d->sw, reg, &val);
	if (ret || flags || read || ((val ^ d->route) & (fields | DCAM_CSI_SEL)))
		pr_err("DCAM%u: could not restore CSI switch (wanted %#x, read %#x)\n",
		       d->id, d->route, val);
}

void w202_dcam_close(struct w202_dcam *d)
{
	unsigned int i;

	if (!d)
		return;
	dcam_halt(d);
	if (d->pixels) {
		if (!d->armed || d->dma_quiet)
			dma_free_noncoherent(&d->pdev->dev, d->dma_size, d->pixels, d->dma,
					     DMA_BIDIRECTIONAL);
		else
			pr_err("DCAM%u: keeping DMA buffers because path did not stop\n", d->id);
	}
	if (d->mask_saved) {
		device_lock(&d->pdev->dev);
		if (!--dma_users) {
			*d->pdev->dev.dma_mask = old_mask;
			d->pdev->dev.coherent_dma_mask = old_coherent_mask;
		}
		device_unlock(&d->pdev->dev);
	}
	if (d->routed)
		dcam_restore_route(d);
	while (d->enabled)
		clk_disable_unprepare(d->clks[--d->enabled]);
	for (i = 0; i < ARRAY_SIZE(d->clks); i++)
		if (!IS_ERR_OR_NULL(d->clks[i]))
			clk_put(d->clks[i]);
	if (d->base)
		iounmap(d->base);
	if (d->pdev)
		put_device(&d->pdev->dev);
	kfree(d);
}

static int dcam_check_direct_dma(struct device_node *np)
{
	struct device_node *vau = of_parse_phandle(np, "iommus", 0);
	struct platform_device *pdev;
	struct resource res;
	void __iomem *base;
	u32 mmu;
	int ret = -ENODEV;

	if (!vau)
		return ret;
	if (!of_device_is_compatible(vau, "unisoc,iommuvaul6p-dcam") ||
	    of_address_to_resource(vau, 1, &res) ||
	    resource_size(&res) < VAU_MMU_EN + sizeof(u32))
		goto put;
	pdev = of_find_device_by_node(vau);
	if (pdev) {
		device_lock(&pdev->dev);
		if (pdev->dev.driver)
			ret = -EBUSY;
		device_unlock(&pdev->dev);
		put_device(&pdev->dev);
		if (ret == -EBUSY)
			goto put;
	}
	base = ioremap(res.start, resource_size(&res));
	if (!base)
		goto put;
	mmu = readl(base + VAU_MMU_EN);
	iounmap(base);
	pr_info("DCAM VAU control=%#x\n", mmu);
	ret = mmu & VAU_TRANSLATE ? -EBUSY : 0;
put:
	of_node_put(vau);
	return ret;
}

static int dcam_prepare_raw(struct w202_dcam *d, struct device_node *np,
			    u16 width, u16 height)
{
	struct device *dev = &d->pdev->dev;
	unsigned int slots = d->continuous ? DCAM_STREAM_SLOTS : 1;
	int ret;

	ret = dcam_check_direct_dma(np);
	if (ret)
		return ret;
	if (!dev->dma_mask || device_iommu_mapped(dev))
		return -ENODEV;

	d->width = width;
	d->height = height;
	d->stride = ALIGN(DIV_ROUND_UP(width * 10, 8), 16);
	if (d->stride / 16 > FIELD_MAX(DCAM_RAW_PITCH))
		return -EINVAL;
	d->frame_size = (size_t)d->stride * height;
	d->slot_size = PAGE_ALIGN(d->frame_size + DCAM_STORE_TAIL) + PAGE_SIZE;
	d->dma_size = d->slot_size * slots;
	/* Keep space for full-width GC13A0 rows after the final guarded slot. */
	if (d->csi == 2)
		d->dma_size += max_t(size_t, d->slot_size, PAGE_ALIGN(8416 * height) + PAGE_SIZE) -
			       d->slot_size;
	if (!dma_users) {
		old_mask = *dev->dma_mask;
		old_coherent_mask = dev->coherent_dma_mask;
		ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
		if (ret)
			return ret;
	}
	dma_users++;
	d->mask_saved = true;
	d->pixels = dma_alloc_noncoherent(dev, d->dma_size, &d->dma, DMA_BIDIRECTIONAL,
					  GFP_KERNEL | __GFP_NOWARN);
	if (!d->pixels)
		return -ENOMEM;
	if (!d->dma || !IS_ALIGNED(d->dma, 16) || d->dma > U32_MAX - d->dma_size)
		return -ERANGE;
	memset(d->pixels, SNAPSHOT_FILL, d->dma_size);
	dma_sync_single_for_device(dev, d->dma, d->dma_size, DMA_BIDIRECTIONAL);
	return 0;
}

static int dcam_start_raw(struct w202_dcam *d)
{
	u32 addr = lower_32_bits(d->dma);
	u32 cfg = FIELD_PREP(DCAM_RAW_PITCH, d->stride / 16) |
		  DCAM_RAW_DIRECT | DCAM_RAW_STORE | DCAM_RAW_MODE;

	/* dcamhw_set_store_addr clears the alternate address selection. */
	writel(readl(d->base + 0x90) & ~BIT(4), d->base + 0x90);
	writel(d->width | (d->height << 16), d->base + DCAM_RAW_SIZE);
	writel(addr, d->base + DCAM_RAW_ADDR);
	if (readl(d->base + DCAM_RAW_ADDR) != addr ||
	    readl(d->base + DCAM_RAW_SIZE) != (d->width | (d->height << 16)))
		return -EIO;
	d->armed = true;
	writel(cfg, d->base + DCAM_RAW_CFG);
	writel(readl(d->base + DCAM_COPY) | DCAM_FORCE_COPY, d->base + DCAM_COPY);
	pr_debug("DCAM%u RAW cfg=%#x size=%#x stride=%u bytes=%zu\n",
		d->id, readl(d->base + DCAM_RAW_CFG),
		readl(d->base + DCAM_RAW_SIZE), d->stride, d->frame_size);
	return readl(d->base + DCAM_RAW_CFG) & DCAM_RAW_BYPASS ? -EIO : 0;
}

static int dcam_arm(struct w202_dcam *d)
{
	u32 cfg = DCAM_MIPI_ENABLE | (d->continuous ? DCAM_MIPI_CONTINUOUS : 0);
	int ret;

	d->events = 0;
	d->events2 = 0;
	memset(d->frames, 0, sizeof(d->frames));
	d->armed = false;
	d->dma_quiet = false;
	d->running = true;
	writel(0, d->base + DCAM_INT_EN);
	writel(0, d->base + DCAM_INT2_EN);
	writel(U32_MAX, d->base + DCAM_INT_CLEAR);
	writel(U32_MAX, d->base + DCAM_INT2_CLEAR);
	writel(0, d->base + DCAM_MIPI_START);
	writel(d->mipi_end, d->base + DCAM_MIPI_END);
	if (d->pixels && readl(d->base + DCAM_MIPI_END) != d->mipi_end)
		return -EIO;
	writel(d->mipi_dt, d->base + DCAM_MIPI_DT);
	if (d->pixels) {
		ret = dcam_start_raw(d);
		if (ret)
			return ret;
	}
	writel(cfg, d->base + DCAM_MIPI_CFG);
	if (readl(d->base + DCAM_MIPI_DT) != d->mipi_dt ||
	    (readl(d->base + DCAM_MIPI_CFG) & cfg) != cfg) {
		pr_err("DCAM%u setup did not latch (cfg=%#x dt=%#x)\n", d->id,
		       readl(d->base + DCAM_MIPI_CFG), readl(d->base + DCAM_MIPI_DT));
		return -EIO;
	}
	return 0;
}

struct w202_dcam *w202_dcam_open(unsigned int csi, unsigned int input, int id,
				u16 width, u16 height, bool raw, bool continuous)
{
	struct w202_dcam *d;
	struct device_node *np;
	struct resource res;
	u32 reset[2], val;
	unsigned int i;
	bool locked = false;
	int ret = -ENODEV;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return ERR_PTR(-ENOMEM);
	d->id = id >= 0 ? id : csi == 3 ? 1 : 0;
	d->csi = csi;
	d->continuous = continuous;
	if (d->id > 1) {
		kfree(d);
		return ERR_PTR(-EINVAL);
	}
	np = of_find_compatible_node(NULL, NULL, "sprd,qogirn6pro-cam");
	if (!np)
		goto out;
	if (!of_device_is_available(np) ||
	    of_property_read_u32(np, "sprd,project-id", &val) || val != 4)
		goto out;
	d->sw = syscon_regmap_lookup_by_phandle(np, "sprd,csi-switch");
	if (IS_ERR(d->sw))
		goto out;
	d->pdev = of_find_device_by_node(np);
	if (!d->pdev)
		goto out;
	device_lock(&d->pdev->dev);
	locked = true;
	if (d->pdev->dev.driver) {
		ret = -EBUSY;
		goto out;
	}

	d->reset = syscon_regmap_lookup_by_phandle_args(np, d->id ? "dcam1_reset" :
						       "dcam0_reset", 2, reset);
	if (IS_ERR(d->reset))
		goto out;
	d->rst_offset = reset[0];
	d->rst_mask = reset[1];

	ret = of_address_to_resource(np, d->id, &res);
	if (ret)
		goto out;
	if (resource_size(&res) < (raw ? DCAM_RAW_ADDR : DCAM_MIPI_DT) + sizeof(u32)) {
		ret = -EINVAL;
		goto out;
	}
	d->base = ioremap(res.start, resource_size(&res));
	if (!d->base) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(d->clks); i++) {
		d->clks[i] = of_clk_get_by_name(np, clock_names[i]);
		if (IS_ERR(d->clks[i])) {
			ret = PTR_ERR(d->clks[i]);
			goto out;
		}
		ret = clk_prepare_enable(d->clks[i]);
		if (ret)
			goto out;
		d->enabled++;
	}
	ret = regmap_read(d->reset, d->rst_offset, &val);
	if (ret)
		goto out;
	if (val & d->rst_mask) {
		ret = -EBUSY;
		goto out;
	}
	ret = dcam_reset(d);
	if (ret)
		goto out;
	if (raw) {
		ret = dcam_prepare_raw(d, np, width, height);
		if (ret)
			goto out;
	}

	ret = regmap_read(d->sw, d->id * 4, &d->route);
	if (ret)
		goto out;
	d->routed = true;
	ret = dcam_route(d, FIELD_PREP(DCAM_CSI_SEL, input), false);
	if (ret)
		goto out;
	ret = regmap_read(d->sw, d->id * 4, &val);
	if (ret)
		goto out;
	pr_info("DCAM%u CSI switch %#x -> %#x\n", d->id, d->route, val);

	d->mipi_end = ((height - 1) << 16) | (width - 1);
	d->mipi_dt = raw ? DCAM_MIPI_RAW10 & ~GENMASK(6, 4) : DCAM_MIPI_RAW10;
	ret = dcam_arm(d);
	if (ret)
		goto out;
	pr_info("CSI%u input=%u -> DCAM%u capture=%ux%u RAW10\n",
		csi, input, d->id, width, height);
	device_unlock(&d->pdev->dev);
	of_node_put(np);
	return d;
out:
	if (locked)
		device_unlock(&d->pdev->dev);
	of_node_put(np);
	w202_dcam_close(d);
	pr_err("DCAM frame check setup failed: %d\n", ret);
	return ERR_PTR(ret);
}

bool w202_dcam_poll(struct w202_dcam *d)
{
	unsigned int i;
	u32 events;

	if (!d)
		return false;
	events = readl(d->base + DCAM_INT_RAW);
	d->events |= events;
	d->events2 |= readl(d->base + DCAM_INT2_RAW);
	if (events & DCAM_FRAME_EVENTS) {
		writel(events & DCAM_FRAME_EVENTS, d->base + DCAM_INT_CLEAR);
		for (i = 0; i < ARRAY_SIZE(d->frames); i++)
			if (events & BIT(i))
				d->frames[i]++;
	}
	if (d->armed && (events & DCAM_RAW_DONE)) {
		writel(0, d->base + DCAM_MIPI_CFG);
		return true;
	}
	return false;
}

static int dcam_check_frame(struct w202_dcam *d, const void *pixels, size_t size, bool report)
{
	unsigned int y, rows = 0;
	size_t guard = d->frame_size + DCAM_STORE_TAIL;
	const u8 *spill;

	for (y = 0; y < d->height; y++)
		if (memchr_inv(pixels + (size_t)y * d->stride, SNAPSHOT_FILL, d->stride))
			rows++;
	if (report || rows != d->height)
		pr_info("DCAM%u RAW store_done=%d changed_rows=%u/%u\n",
			d->id, !!(d->events & DCAM_RAW_DONE), rows, d->height);
	/* The last store burst may include one additional 16-byte block. */
	spill = memchr_inv(pixels + guard, SNAPSHOT_FILL, size - guard);
	if (spill) {
		pr_err("DCAM%u RAW write beyond final burst at byte %zu\n",
		       d->id, (size_t)(spill - (const u8 *)pixels));
		return -EOVERFLOW;
	}
	return rows == d->height ? 0 : -ENODATA;
}

int w202_dcam_result(struct w202_dcam *d)
{
	int ret;

	if (!d)
		return 0;
	pr_info("DCAM%u events=%#x events2=%#x bit0/1/2/3=%u/%u/%u/%u\n",
		d->id, d->events, d->events2, d->frames[0], d->frames[1],
		d->frames[2], d->frames[3]);
	if (!d->armed)
		return d->events & DCAM_FRAME_EVENTS ? 0 : -ENODATA;

	ret = dcam_halt(d);
	if (ret)
		return ret;
	dma_sync_single_for_cpu(&d->pdev->dev, d->dma, d->dma_size, DMA_BIDIRECTIONAL);
	ret = dcam_check_frame(d, d->pixels, d->dma_size, true);
	if (ret)
		return ret;
	if (!(d->events & DCAM_RAW_DONE))
		return -ENODATA;
	snapshot = vmalloc(d->frame_size);
	if (!snapshot)
		return -ENOMEM;
	snapshot_size = d->frame_size;
	memcpy(snapshot, d->pixels, snapshot_size);
	ret = misc_register(&snapshot_dev);
	if (ret) {
		vfree(snapshot);
		snapshot = NULL;
	}
	return ret;
}

static int dcam_wait_raw_done(struct w202_dcam *d)
{
	u32 events;
	int ret;

	ret = readl_poll_timeout(d->base + DCAM_INT_RAW, events, events & DCAM_RAW_DONE,
				 75, DCAM_FRAME_TIMEOUT_US);
	d->events = events;
	if (!ret)
		writel(DCAM_RAW_DONE, d->base + DCAM_INT_CLEAR);
	return ret;
}

static void dcam_queue_raw(struct w202_dcam *d, unsigned int index)
{
	writel(lower_32_bits(d->dma + index * d->slot_size), d->base + DCAM_RAW_ADDR);
	writel(DCAM_RAW_AUTO_COPY, d->base + DCAM_COPY);
	/* Reading after the strobe also excludes a frame that started during it. */
	d->queued_at = readl(d->base + DCAM_FRAME_COUNT);
}

static u8 dcam_mix(u8 a, u8 b)
{
	return (2 * a + b + 1) / 3;
}

static void dcam_scale_row(const u8 *a, const u8 *b, u8 *out)
{
	unsigned int x;

	/*
	 * Scale each Bayer color separately. Three input samples of a color
	 * cover two output samples, with the middle input split between them.
	 * The downstream YUYV converter uses only the upper eight bits.
	 */
	for (x = 0; x < W202_REAR_WINDOW_WIDTH; x += 12, a += 15, b += 15, out += 10) {
		u8 p[12];
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(p); i++) {
			unsigned int j = i + i / 4;

			p[i] = dcam_mix(a[j], b[j]);
		}
		out[0] = dcam_mix(p[0], p[2]);
		out[1] = dcam_mix(p[1], p[3]);
		out[2] = dcam_mix(p[4], p[2]);
		out[3] = dcam_mix(p[5], p[3]);
		out[5] = dcam_mix(p[6], p[8]);
		out[6] = dcam_mix(p[7], p[9]);
		out[7] = dcam_mix(p[10], p[8]);
		out[8] = dcam_mix(p[11], p[9]);
		out[4] = out[9] = 0;
	}
}

static void dcam_scale_frame(const u8 *pixels, u8 *out)
{
	const unsigned int in_stride = W202_REAR_WINDOW_WIDTH * 5 / 4;
	const unsigned int out_stride = W202_VIDEO_STRIDE;
	unsigned int y;

	for (y = 0; y < W202_REAR_WINDOW_HEIGHT; y += 6) {
		dcam_scale_row(pixels, pixels + 2 * in_stride, out);
		dcam_scale_row(pixels + in_stride, pixels + 3 * in_stride, out + out_stride);
		dcam_scale_row(pixels + 4 * in_stride, pixels + 2 * in_stride, out + 2 * out_stride);
		dcam_scale_row(pixels + 5 * in_stride, pixels + 3 * in_stride, out + 3 * out_stride);
		pixels += 6 * in_stride;
		out += 4 * out_stride;
	}
}

int w202_dcam_capture(struct w202_dcam *d, void *dst, bool scale_preview)
{
	struct device *dev = &d->pdev->dev;
	size_t offset, size;
	void *pixels;
	u32 frame;
	int ret;

	if (!d->running || !d->continuous)
		return -EIO;
	if (scale_preview && (d->width != W202_REAR_WINDOW_WIDTH ||
			      d->height != W202_REAR_WINDOW_HEIGHT ||
			      d->stride != W202_REAR_WINDOW_WIDTH * 5 / 4))
		return -EINVAL;
	if (!d->primed) {
		ret = dcam_wait_raw_done(d);
		if (ret)
			goto halt;
		dcam_queue_raw(d, 1);
		d->primed = true;
	}
	/*
	 * The next frame start latches RAW's new address. Discard any older
	 * completion, then wait for the store to drain before reading the
	 * retired buffer. A third buffer lets us queue ahead of the copy.
	 */
	ret = readl_poll_timeout(d->base + DCAM_FRAME_COUNT, frame,
				 (u8)frame != d->queued_at, 75, DCAM_FRAME_TIMEOUT_US);
	if (ret)
		goto halt;
	writel(DCAM_RAW_DONE, d->base + DCAM_INT_CLEAR);
	ret = dcam_wait_raw_done(d);
	if (ret)
		goto halt;

	dcam_queue_raw(d, (d->retired + 2) % DCAM_STREAM_SLOTS);
	offset = d->retired * d->slot_size;
	size = d->retired == DCAM_STREAM_SLOTS - 1 ? d->dma_size - offset : d->slot_size;
	pixels = d->pixels + offset;
	d->retired = (d->retired + 1) % DCAM_STREAM_SLOTS;
	dma_sync_single_range_for_cpu(dev, d->dma, offset, size, DMA_BIDIRECTIONAL);
	ret = dcam_check_frame(d, pixels, size, false);
	if (ret)
		goto halt;
	if (scale_preview)
		dcam_scale_frame(pixels, dst);
	else
		memcpy(dst, pixels, d->frame_size);
	memset(pixels, SNAPSHOT_FILL, d->frame_size);
	dma_sync_single_range_for_device(dev, d->dma, offset, size, DMA_BIDIRECTIONAL);
	return 0;
halt:
	pr_err("DCAM%u stream stopped: %d (frame=%#x, queued at %#x, events=%#x/%#x)\n",
	       d->id, ret, readl(d->base + DCAM_FRAME_COUNT), d->queued_at,
	       readl(d->base + DCAM_INT_RAW), readl(d->base + DCAM_INT2_RAW));
	dcam_halt(d);
	return ret;
}
