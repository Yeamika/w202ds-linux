// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include "w202_camera_csi.h"
#include "w202_camera_dcam.h"
#include "w202_camera_video.h"

#define CSI_VERSION		0x00
#define CSI_N_LANES		0x04
#define CSI_PHY_SHUTDOWNZ	0x08
#define CSI_DPHY_RSTZ		0x0c
#define CSI_RESETN		0x10
#define CSI_IPG_CFG		0x14
#define CSI_MASK1		0x28
#define CSI_MASK2		0x2c
#define CSI_PHY_TEST_CTRL	0x48
#define CSI_IPG_COLOR0		0x50
#define CSI_IPG_COLOR1		0x54
#define CSI_IPG_COLOR2		0x58
#define CSI_IPG_PHASE		0x5c
#define CSI_IPG_BLANK		0x6c
#define CSI_PHY_SELECT		0x70
#define CSI_RX_CFG		0x78
#define CSI_IPG_VC		0x90
#define CSI_PHY_TEST_CTRL_B	0xa0

#define MM_DCAM_SOFT_RST	0xc8
#define MM_DCAM_BLOCK_EN	0x0c
#define AON_CGM_CLK_TOP_REG1	0x13c
#define PMU_ANALOG_PHY_PWRON	0xa0

struct csi_update {
	struct regmap *map;
	u32 reg, mask, before;
};

struct w202_csi {
	void __iomem *base;
	struct clk *gate, *pattern_clk;
	struct regmap *ahb, *aon, *pmu, *analog;
	struct csi_update updates[6];
	struct platform_device *pdev;
	struct i2c_client *client;
	struct w202_dcam *dcam;
	unsigned int count, id;
	bool clock_on, pattern_clk_on, touched, shared, sensor_on;
};

/* All open/close calls are serialized by the camera power manager. */
static struct csi_update shared_updates[3];
static unsigned int shared_count, shared_users;

static int save_update(struct csi_update *u, struct regmap *map, u32 reg,
		       u32 mask, u32 val)
{
	u32 prev;
	int ret;

	ret = regmap_read(map, reg, &prev);
	if (ret)
		return ret;
	*u = (struct csi_update){ map, reg, mask, prev };
	return regmap_update_bits(map, reg, mask, val);
}

static int csi_update(struct w202_csi *csi, struct regmap *map, u32 reg,
		      u32 mask, u32 val)
{
	if (WARN_ON(csi->count == ARRAY_SIZE(csi->updates)))
		return -E2BIG;
	return save_update(&csi->updates[csi->count++], map, reg, mask, val);
}

static void restore_updates(struct csi_update *updates, unsigned int *count)
{
	while (*count) {
		struct csi_update *u = &updates[--(*count)];

		if (u->map && regmap_update_bits(u->map, u->reg, u->mask, u->before))
			pr_err("could not restore CSI syscon %#x mask %#x\n", u->reg, u->mask);
		u->map = NULL;
	}
}

static int csi_enable_shared(struct w202_csi *csi)
{
	int ret;

	csi->shared = true;
	if (shared_users++)
		return 0;
	ret = save_update(&shared_updates[shared_count++], csi->aon,
			  AON_CGM_CLK_TOP_REG1, BIT(15), BIT(15));
	if (!ret)
		ret = save_update(&shared_updates[shared_count++], csi->ahb,
				  MM_DCAM_BLOCK_EN, BIT(2) | BIT(5), BIT(2) | BIT(5));
	if (!ret)
		ret = save_update(&shared_updates[shared_count++], csi->pmu,
				  PMU_ANALOG_PHY_PWRON, GENMASK(4, 0), GENMASK(4, 0));
	return ret;
}

static void csi_bits(struct w202_csi *csi, u32 off, u32 mask, u32 val)
{
	u32 before = readl(csi->base + off);

	writel((before & ~mask) | (val & mask), csi->base + off);
}

static int csi_pulse(struct regmap *map, u32 reg, u32 mask)
{
	int ret;
	u32 prev;

	ret = regmap_read(map, reg, &prev);
	if (ret)
		return ret;
	if (prev & mask)
		return -EBUSY;
	ret = regmap_update_bits(map, reg, mask, mask);
	if (ret)
		return ret;
	udelay(1);
	return regmap_update_bits(map, reg, mask, 0);
}

static int csi_open(struct w202_csi *csi, struct device_node *np, unsigned int lanes,
		    unsigned int bank, bool test_pattern)
{
	struct device_node *pmu;
	struct resource res;
	u32 rst = BIT(11 - csi->id);
	u32 version, gates;
	int ret;

	csi->ahb = syscon_regmap_lookup_by_phandle(np, "sprd,cam-ahb-syscon");
	csi->aon = syscon_regmap_lookup_by_phandle(np, "sprd,aon-apb-syscon");
	csi->analog = syscon_regmap_lookup_by_phandle(np, csi->id == 2 ?
			"sprd,anlg_phy_g4l_controller" : "sprd,anlg_phy_g4_controller");
	/* The stock CSI nodes do not have a PMU phandle. */
	pmu = of_find_node_by_path("/soc/syscon@64910000");
	if (!pmu)
		return -ENODEV;
	csi->pmu = syscon_node_to_regmap(pmu);
	of_node_put(pmu);
	if (IS_ERR(csi->ahb) || IS_ERR(csi->aon) || IS_ERR(csi->analog) ||
	    IS_ERR(csi->pmu))
		return -ENODEV;
	csi->gate = of_clk_get_by_name(np, "clk_csi_eb");
	if (IS_ERR(csi->gate))
		return PTR_ERR(csi->gate);
	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;
	if (resource_size(&res) < 0xb0)
		return -EINVAL;
	csi->base = ioremap(res.start, resource_size(&res));
	if (!csi->base)
		return -ENOMEM;

	ret = csi_pulse(csi->ahb, MM_DCAM_SOFT_RST, rst);
	if (ret)
		return ret;
	ret = clk_prepare_enable(csi->gate);
	if (ret)
		return ret;
	csi->clock_on = true;
	if (test_pattern) {
		csi->pattern_clk = of_clk_get_by_name(np, "mipi_csi_src_eb");
		if (IS_ERR(csi->pattern_clk))
			return PTR_ERR(csi->pattern_clk);
		ret = clk_prepare_enable(csi->pattern_clk);
		if (ret)
			return ret;
		csi->pattern_clk_on = true;
	}
	ret = csi_enable_shared(csi);
	if (ret)
		return ret;
	if (bank != 2) {
		ret = csi_update(csi, csi->analog, 0x58, BIT(7), BIT(7));
		if (ret)
			return ret;
	}
	if (bank != 1) {
		ret = csi_update(csi, csi->analog, 0x68, BIT(6), BIT(6));
		if (ret)
			return ret;
	}
	ret = csi_update(csi, csi->analog, 0x5c, BIT(4), bank ? 0 : BIT(4));
	if (ret)
		return ret;
	udelay(10);
	ret = csi_pulse(csi->ahb, MM_DCAM_SOFT_RST, rst);
	if (ret)
		return ret;
	version = readl(csi->base + CSI_VERSION);
	ret = regmap_read(csi->ahb, MM_DCAM_BLOCK_EN, &gates);
	if (ret)
		return ret;
	pr_info("CSI%u version=%#x MM_DCAM_BLOCK_EN=%#x PHY bank=%u\n",
		csi->id, version, gates, bank);
	if (version == U32_MAX || !(gates & BIT(12 + csi->id)))
		return -EIO;
	csi->touched = true;
	csi_bits(csi, CSI_RESETN, BIT(0), 0);
	csi_bits(csi, CSI_RESETN, BIT(0), BIT(0));
	csi_bits(csi, CSI_PHY_SHUTDOWNZ, BIT(0), BIT(0));
	csi_bits(csi, CSI_DPHY_RSTZ, BIT(0), 0);
	csi_bits(csi, CSI_DPHY_RSTZ, BIT(0), BIT(0));

	/* CSI02 uses the combined four-lane PHY; CSI03 uses its two-lane bank. */
	ret = csi_update(csi, csi->analog, 0xa8, BIT(0), BIT(0));
	if (ret)
		return ret;
	csi_bits(csi, CSI_PHY_TEST_CTRL, BIT(0), BIT(0));
	csi_bits(csi, CSI_PHY_TEST_CTRL_B, BIT(0), BIT(0));
	ret = regmap_update_bits(csi->analog, 0xa8, BIT(0), 0);
	if (ret)
		return ret;
	csi_bits(csi, CSI_PHY_TEST_CTRL, BIT(0), 0);
	csi_bits(csi, CSI_PHY_TEST_CTRL_B, BIT(0), 0);
	csi_bits(csi, CSI_PHY_SELECT, GENMASK(6, 5),
		 bank == 1 ? GENMASK(6, 5) : bank == 2 ? BIT(5) : 0);
	if (bank != 1) {
		csi_bits(csi, CSI_PHY_SHUTDOWNZ, BIT(1), BIT(1));
		csi_bits(csi, CSI_DPHY_RSTZ, BIT(1), BIT(1));
	}
	if (bank != 2) {
		ret = csi_pulse(csi->analog, 0x58, BIT(0));
		if (ret)
			return ret;
	}
	if (bank != 1) {
		ret = csi_pulse(csi->analog, 0x6c, BIT(16));
		if (ret)
			return ret;
	}
	if (bank == 2) {
		ret = csi_update(csi, csi->analog, 0x68, GENMASK(4, 2), GENMASK(4, 2));
		if (ret)
			return ret;
		ret = csi_update(csi, csi->analog, 0xac, GENMASK(11, 9), GENMASK(11, 9));
		if (ret)
			return ret;
	}

	csi_bits(csi, CSI_N_LANES, GENMASK(2, 0), lanes - 1);
	udelay(10);
	writel(0x1ffffff, csi->base + CSI_MASK1);
	udelay(10);
	writel(0xffffff, csi->base + CSI_MASK2);
	udelay(10);
	writel(7, csi->base + CSI_RX_CFG);
	if ((readl(csi->base + CSI_N_LANES) & 7) != lanes - 1 ||
	    (readl(csi->base + CSI_RX_CFG) & 7) != 7) {
		pr_err("CSI%u did not latch setup: lanes=%#x cfg=%#x\n",
		       csi->id, readl(csi->base + CSI_N_LANES),
		       readl(csi->base + CSI_RX_CFG));
		return -EIO;
	}

	return 0;
}

static void csi_close(struct w202_csi *csi)
{
	if (csi->touched) {
		csi_bits(csi, CSI_PHY_SHUTDOWNZ, GENMASK(1, 0), 0);
		csi_bits(csi, CSI_DPHY_RSTZ, GENMASK(1, 0), 0);
		csi_bits(csi, CSI_RESETN, BIT(0), 0);
	}
	if (csi->clock_on)
		clk_disable_unprepare(csi->gate);
	if (csi->pattern_clk_on)
		clk_disable_unprepare(csi->pattern_clk);
	restore_updates(csi->updates, &csi->count);
	if (csi->shared && !--shared_users)
		restore_updates(shared_updates, &shared_count);
	if (csi->base)
		iounmap(csi->base);
	if (!IS_ERR_OR_NULL(csi->gate))
		clk_put(csi->gate);
	if (!IS_ERR_OR_NULL(csi->pattern_clk))
		clk_put(csi->pattern_clk);
}

int w202_sensor_write(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[] = { reg >> 8, reg, val };
	int ret = i2c_master_send(client, buf, sizeof(buf));

	return ret == sizeof(buf) ? 0 : ret < 0 ? ret : -EIO;
}

static int gc13a0_crop(struct i2c_client *client, u16 width, u16 height)
{
	bool center = width == W202_REAR_WINDOW_WIDTH && height == W202_REAR_WINDOW_HEIGHT;
	/* Start from the stock (8, 8) offset and preserve the Bayer phase. */
	u16 x = center ? 8 + ((4208 - width) / 2 & ~1) : 8;
	u16 y = center ? 8 + ((3120 - height) / 2 & ~1) : 8;
	const struct sensor_reg crop[] = {
		{ 0x0351, x >> 8 }, { 0x0352, x },
		{ 0x0353, y >> 8 }, { 0x0354, y },
		{ 0x034c, width >> 8 }, { 0x034d, width },
		{ 0x034e, height >> 8 }, { 0x034f, height },
		{ 0x00e1, width >> 8 }, { 0x00e2, width },
		{ 0x00e3, height >> 8 }, { 0x00e4, height },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(crop); i++) {
		u8 addr[] = { crop[i].addr >> 8, crop[i].addr }, val;
		struct i2c_msg msgs[] = {
			{ .addr = client->addr, .len = sizeof(addr), .buf = addr },
			{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = &val },
		};

		ret = w202_sensor_write(client, crop[i].addr, crop[i].val);
		if (ret)
			return ret;
		ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret != ARRAY_SIZE(msgs) || val != crop[i].val)
			return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static int sensor_mode(struct i2c_client *client, const struct sensor_reg *mode,
		       unsigned int num_regs, u16 width, u16 height)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num_regs; i++) {
		ret = w202_sensor_write(client, mode[i].addr, mode[i].val);
		if (ret) {
			pr_err("sensor mode register %#x failed: %d\n", mode[i].addr, ret);
			return ret;
		}
		if (mode[i].addr == 0x0103)
			usleep_range(3000, 4000);
	}
	/* Factory SC520CS stream-on callback sets this module's black level. */
	if (client->addr == 0x36) {
		ret = w202_sensor_write(client, 0x550f, 0xd0);
		if (ret)
			return ret;
	}
	if (client->addr == 0x39 && width < 4208) {
		ret = gc13a0_crop(client, width, height);
		if (ret)
			return ret;
	}
	usleep_range(1000, 1500);
	return 0;
}

static int csi_pattern(struct w202_csi *csi, bool enable)
{
	if (!enable) {
		csi_bits(csi, CSI_IPG_CFG, BIT(0), 0);
		return 0;
	}

	/* Same RAW color bars and timing used by the stock CSI IPG. */
	csi_bits(csi, CSI_IPG_VC, GENMASK(3, 0), 0);
	csi_bits(csi, CSI_IPG_COLOR0, GENMASK(29, 0), 0x000003ff);
	csi_bits(csi, CSI_IPG_COLOR1, GENMASK(29, 0), 0x000ffc00);
	csi_bits(csi, CSI_IPG_COLOR2, GENMASK(29, 0), 0x3ff00000);
	csi_bits(csi, CSI_IPG_PHASE, GENMASK(1, 0), 2);
	csi_bits(csi, CSI_IPG_BLANK, GENMASK(24, 0), GENMASK(24, 0));
	csi_bits(csi, CSI_IPG_CFG, GENMASK(29, 0),
		 (60 << 21) | (26 << 13) | (40 << 4) | BIT(3) | BIT(1) | BIT(0));
	return readl(csi->base + CSI_IPG_CFG) & BIT(0) ? 0 : -EIO;
}

static void csi_sample(struct w202_csi *csi, struct i2c_client *client,
			       struct w202_dcam *dcam, bool test_pattern, int *result)
{
	static const u8 offsets[] = { 0x04, 0x08, 0x0c, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x34,
				      0x38, 0x40, 0x44, 0x54, 0x58, 0x5c,
				      0x60, 0x64, 0x70, 0x74, 0x7c, 0xa4, 0xa8 };
	u32 before[ARRAY_SIZE(offsets)], seen[ARRAY_SIZE(offsets)];
	u32 all[ARRAY_SIZE(offsets)];
	unsigned int i, j;
	int stop;

	for (j = 0; j < ARRAY_SIZE(offsets); j++) {
		before[j] = readl(csi->base + offsets[j]);
		seen[j] = 0;
		all[j] = U32_MAX;
	}
	*result = test_pattern ? csi_pattern(csi, true) :
				w202_sensor_write(client, 0x0100, 1);
	if (!*result) {
		for (i = 0; i < 2400; i++) {
			for (j = 0; j < ARRAY_SIZE(offsets); j++) {
				u32 data = readl(csi->base + offsets[j]);

				seen[j] |= data;
				all[j] &= data;
			}
			if (w202_dcam_poll(dcam))
				break;
			usleep_range(250, 400);
		}
	}
	stop = test_pattern ? csi_pattern(csi, false) :
			      w202_sensor_write(client, 0x0100, 0);
	if (!*result && stop)
		*result = stop;
	if (stop)
		pr_err("CSI source stream-off failed: %d\n", stop);
	if (!*result)
		*result = w202_dcam_result(dcam);
	msleep(50);

	for (j = 0; j < ARRAY_SIZE(offsets); j++)
		pr_info("CSI%u +%02x idle=%08x active_or=%08x active_and=%08x stopped=%08x\n",
			csi->id, offsets[j], before[j], seen[j], all[j],
			readl(csi->base + offsets[j]));
}

static struct w202_csi *csi_prepare(struct device_node *sensor, struct i2c_client *client,
				    unsigned int lanes, const struct sensor_reg *mode,
				    unsigned int num_regs, u16 width, u16 height,
				    bool frame_sync, unsigned int bank, bool test_pattern,
				    bool raw, int dcam_id, bool continuous)
{
	struct device_node *np;
	struct w202_csi *csi;
	u32 phy, version;
	int ret = -ENODEV;

	csi = kzalloc(sizeof(*csi), GFP_KERNEL);
	if (!csi)
		return ERR_PTR(-ENOMEM);
	csi->client = client;
	np = of_parse_phandle(sensor, "csi", 0);
	if (!np)
		goto fail;
	if (!of_device_is_available(np) ||
	    !of_device_is_compatible(np, "sprd,csi-controller") ||
	    of_property_read_u32(np, "sprd,ip-version", &version) || version != 0x301 ||
	    of_property_read_u32(np, "sprd,csi-id", &csi->id) ||
	    of_property_read_u32(sensor, "sprd,phyid", &phy) || phy != csi->id ||
	    (csi->id != 2 && csi->id != 3) ||
	    lanes != (csi->id == 2 ? 4 : 2))
		goto put;
	csi->pdev = of_find_device_by_node(np);
	if (!csi->pdev)
		goto put;
	device_lock(&csi->pdev->dev);
	if (csi->pdev->dev.driver) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = csi_open(csi, np, lanes, bank, test_pattern);
	if (!ret && !test_pattern)
		ret = sensor_mode(client, mode, num_regs, width, height);
	if (!ret && frame_sync) {
		/* The switch has two inputs for each of the split CSI PHYs. */
		unsigned int input = (csi->id == 2 ? 2 : 4) + (bank == 2);

		csi->dcam = w202_dcam_open(csi->id, input, dcam_id, test_pattern ? 320 : width,
					   test_pattern ? 240 : height, raw, continuous);
		if (IS_ERR(csi->dcam)) {
			ret = PTR_ERR(csi->dcam);
			csi->dcam = NULL;
		}
	}
unlock:
	device_unlock(&csi->pdev->dev);
put:
	of_node_put(np);
	if (!ret)
		return csi;
fail:
	w202_csi_stop(csi);
	return ERR_PTR(ret);
}

void w202_csi_stop(struct w202_csi *csi)
{
	if (!csi)
		return;
	if (csi->sensor_on && w202_sensor_write(csi->client, 0x0100, 0))
		pr_err("CSI%u: sensor stream-off failed\n", csi->id);
	w202_dcam_close(csi->dcam);
	csi_close(csi);
	if (csi->pdev)
		put_device(&csi->pdev->dev);
	kfree(csi);
}

struct w202_csi *w202_csi_prepare_video(struct device_node *sensor, struct i2c_client *client,
					unsigned int lanes, const struct sensor_reg *mode,
					unsigned int num_regs, u16 width, u16 height)
{
	return csi_prepare(sensor, client, lanes, mode, num_regs, width, height,
			   true, 0, false, true, -1, true);
}

int w202_csi_enable(struct w202_csi *csi)
{
	csi->sensor_on = true;
	return w202_sensor_write(csi->client, 0x0100, 1);
}

int w202_csi_capture(struct w202_csi *csi, void *dst, bool scale_preview)
{
	return w202_dcam_capture(csi->dcam, dst, scale_preview);
}

int w202_csi_probe(struct device_node *sensor, struct i2c_client *client,
		   unsigned int lanes, const struct sensor_reg *mode,
		   unsigned int num_regs, u16 width, u16 height, bool frame_sync,
		   unsigned int bank, bool test_pattern, bool raw, int dcam_id)
{
	struct w202_csi *csi = csi_prepare(sensor, client, lanes, mode, num_regs,
					   width, height, frame_sync, bank, test_pattern,
					   raw, dcam_id, false);
	int ret;

	if (IS_ERR(csi))
		return PTR_ERR(csi);
	csi_sample(csi, client, csi->dcam, test_pattern, &ret);
	w202_csi_stop(csi);
	return ret;
}
