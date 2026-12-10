// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include "w202_camera_csi.h"
#include "w202_camera_dcam.h"
#include "w202_camera_video.h"
#include "w202_sensor_modes.h"

struct field {
	struct regmap *map;
	u32 offset, mask, initial;
	bool changed;
};

struct pd {
	struct field automatic, force, state;
};

struct sensor {
	const char *path, *compatible, *name;
	u16 addr, id_reg, id, width, height;
	int core_uv;
	bool reset_before_clock;
	unsigned int lanes, num_regs;
	const struct sensor_reg *mode;
};

static const struct sensor front = {
	.path = "/soc/ap-ahb/i2c@2250000/sensor-sub@5a",
	.compatible = "sprd,sensor-sub", .name = "front SC520CS",
	.addr = 0x36, .id_reg = 0x3107, .id = 0xee4b,
	.width = 1280, .height = 720,
	.core_uv = 1200000, .reset_before_clock = true,
	.lanes = 2, .mode = sc520cs_720p, .num_regs = ARRAY_SIZE(sc520cs_720p),
};

static const struct sensor back = {
	.path = "/soc/ap-ahb/i2c@2240000/sensor-main@20",
	.compatible = "sprd,sensor-main", .name = "back GC13A0",
	.addr = 0x39, .id_reg = 0x03f0, .id = 0x13a0,
	.width = 4208, .height = 3120,
	.core_uv = 1260000,
	.lanes = 4, .mode = gc13a0_full, .num_regs = ARRAY_SIZE(gc13a0_full),
};

static char *target;
module_param(target, charp, 0400);
MODULE_PARM_DESC(target, "front or back; omit for read-only power status");

static bool wake;
module_param(wake, bool, 0400);
MODULE_PARM_DESC(wake, "Temporarily power up camera/DCAM if off");

static bool link;
module_param(link, bool, 0400);
MODULE_PARM_DESC(link, "Exercise the sensor and CSI receiver for one second");

static bool frame_sync;
module_param(frame_sync, bool, 0400);
MODULE_PARM_DESC(frame_sync, "With link=1, check for frame events in DCAM");

static bool test_pattern;
module_param(test_pattern, bool, 0400);
MODULE_PARM_DESC(test_pattern, "With frame_sync=1, exercise DCAM using the internal CSI pattern");

static bool raw;
module_param(raw, bool, 0400);
MODULE_PARM_DESC(raw, "With frame_sync=1, attempt a single RAW10 frame");

static bool front_full;
module_param(front_full, bool, 0400);
MODULE_PARM_DESC(front_full, "Use the alternate 2592x1944 front camera mode");

static unsigned int front_bank;
module_param(front_bank, uint, 0400);
MODULE_PARM_DESC(front_bank, "Front PHY: 0 combined, 1 master, 2 slave");

static int dcam_id = -1;
module_param(dcam_id, int, 0400);
MODULE_PARM_DESC(dcam_id, "Select DCAM0 or DCAM1 for a routing test");

static bool video;
module_param(video, bool, 0400);
MODULE_PARM_DESC(video, "Register V4L2 capture nodes; omit target to register both cameras");

static bool rear_wide = true;
module_param(rear_wide, bool, 0644);
MODULE_PARM_DESC(rear_wide, "Downsample a wider rear sensor window for YUYV preview");

static DEFINE_MUTEX(capture_lock);

struct sensor_rail {
	struct regulator *reg;
	int old_uv;
	bool changed, enabled;
};

static const char *const supplies[] = { "vddio", "vddcamd", "vddcama" };
static struct sensor_rail io_rail;
static struct device_node *io_supply;
static unsigned int io_users;

struct sensor_power {
	struct i2c_client *board, *client;
	struct sensor_rail rails[ARRAY_SIZE(supplies) - 1];
	struct clk *clk, *gate, *parent, *old_parent;
	struct gpio_desc *reset;
	unsigned long old_rate;
	int old_direction, old_reset;
	bool clk_on, gate_on, clock_modified, reset_modified, io_on;
};

struct w202_stream {
	struct sensor_power power;
	struct w202_csi *csi;
	struct sensor_rail motor_rail;
	struct i2c_client *actuator;
	unsigned int focus_position;
	unsigned int exposure, max_exposure, gain, ae_wait;
	bool front, wide_preview;
};

#define W202_EXPOSURE_GAIN_ONE 1024
#define W202_EXPOSURE_GAIN_MAX (4 * W202_EXPOSURE_GAIN_ONE)

static int get_field(struct device_node *np, const char *name, struct field *f)
{
	u32 args[2];
	int ret;

	f->map = syscon_regmap_lookup_by_phandle_args(np, name, 2, args);
	if (IS_ERR(f->map))
		return PTR_ERR(f->map);
	f->offset = args[0];
	f->mask = args[1];
	ret = regmap_read(f->map, f->offset, &f->initial);
	if (!ret)
		f->initial &= f->mask;
	return ret;
}

static int clear_field(struct field *f)
{
	int ret;

	if (!f->initial)
		return 0;
	ret = regmap_update_bits(f->map, f->offset, f->mask, 0);
	if (!ret)
		f->changed = true;
	return ret;
}

static void restore_field(struct field *f)
{
	if (f->changed && regmap_update_bits(f->map, f->offset, f->mask,
					     f->initial))
		pr_err("failed to restore power control %#x mask %#x\n",
		       f->offset, f->mask);
}

static int power_up(struct pd *pd)
{
	unsigned int val;
	int ret;

	ret = clear_field(&pd->automatic);
	if (ret)
		return ret;
	ret = clear_field(&pd->force);
	if (ret)
		return ret;
	return regmap_read_poll_timeout(pd->state.map, pd->state.offset, val,
					!(val & pd->state.mask), 300, 15000);
}

static int read_reg(struct i2c_client *client, u16 reg, u8 *value)
{
	u8 address[] = { reg >> 8, reg };
	struct i2c_msg msgs[] = {
		{ .addr = client->addr, .len = sizeof(address), .buf = address },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = value },
	};
	int ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));

	return ret == ARRAY_SIZE(msgs) ? 0 : ret < 0 ? ret : -EIO;
}

static int sensor_read_pair(struct i2c_client *client, u16 reg, unsigned int *value)
{
	u8 hi, lo;
	int ret = read_reg(client, reg, &hi);

	if (!ret)
		ret = read_reg(client, reg + 1, &lo);
	if (!ret)
		*value = hi << 8 | lo;
	return ret;
}

static int exposure_init(struct w202_stream *s)
{
	struct i2c_client *client = s->power.client;
	unsigned int vts, exposure;
	unsigned int margin = s->front ? 4 : 18;
	int ret;

	ret = sensor_read_pair(client, s->front ? 0x320e : 0x0340, &vts);
	if (ret)
		return ret;
	if (vts <= margin + 4)
		return -ERANGE;

	ret = sensor_read_pair(client, s->front ? 0x3e00 : 0x0202, &exposure);
	if (ret)
		return ret;
	if (s->front) {
		/* The stock callback packs the shutter in half-line units. */
		u8 low;

		ret = read_reg(client, 0x3e02, &low);
		if (ret)
			return ret;
		exposure = (exposure << 3) | (low >> 5);
	}
	s->max_exposure = min(vts - margin, s->front ? 0x7fffu : 0xffeeu);
	s->exposure = exposure;
	s->gain = W202_EXPOSURE_GAIN_ONE;
	s->ae_wait = 2;
	return 0;
}

static int write_exposure(struct w202_stream *s, unsigned int lines)
{
	struct i2c_client *client = s->power.client;
	int ret;

	if (!s->front) {
		ret = w202_sensor_write(client, 0x0202, lines >> 8);
		return ret ?: w202_sensor_write(client, 0x0203, lines);
	}
	ret = w202_sensor_write(client, 0x3e00, lines >> 11);
	if (!ret)
		ret = w202_sensor_write(client, 0x3e01, lines >> 3);
	return ret ?: w202_sensor_write(client, 0x3e02, (lines & 7) << 5);
}

static int write_gain(struct w202_stream *s, unsigned int gain)
{
	struct i2c_client *client = s->power.client;
	unsigned int coarse, fine;
	int ret;

	if (!s->front) {
		/* The GC13A0 factory callback uses 0x400 for unity gain. */
		ret = w202_sensor_write(client, 0x0204, gain >> 8);
		return ret ?: w202_sensor_write(client, 0x0205, gain);
	}

	/* SC520CS uses coarse steps and a fine multiplier starting at 0x80. */
	fine = gain / 32;
	if (fine >= 128) {
		coarse = 0x09;
	} else if (fine >= 64) {
		coarse = 0x08;
		fine *= 2;
	} else {
		coarse = 0;
		fine *= 4;
	}
	ret = w202_sensor_write(client, 0x3e09, coarse);
	return ret ?: w202_sensor_write(client, 0x3e07, fine);
}

static int auto_expose(struct w202_stream *s, unsigned int level, unsigned int *gain)
{
	const unsigned int target = 48;
	unsigned int next, previous = max(s->exposure, 4u);
	int ret;

	*gain = s->gain;
	if (s->ae_wait) {
		s->ae_wait--;
		return s->exposure;
	}
	if (level >= target - 5 && level <= target + 5 &&
	    s->exposure && s->exposure <= s->max_exposure)
		return s->exposure;

	/* Use shutter first in dim light, then gain without extending frame time. */
	if (s->gain > W202_EXPOSURE_GAIN_ONE ||
	    (s->exposure == s->max_exposure && level < target - 5)) {
		next = clamp(s->gain * target / max(level, 1u),
			     max(s->gain / 2, (unsigned int)W202_EXPOSURE_GAIN_ONE),
			     min(s->gain * 2, (unsigned int)W202_EXPOSURE_GAIN_MAX));
		if (s->front)
			next = DIV_ROUND_CLOSEST(next, 32) * 32;
		if (next != s->gain) {
			ret = write_gain(s, next);
			if (ret)
				return ret;
			*gain = s->gain = next;
			s->ae_wait = 3;
		}
		return s->exposure;
	}
	next = previous * target / max(level, 1u);
	/* Limit each correction, and leave time for the next sensor frame to latch. */
	next = clamp(next, max(previous / 2, 4u), previous * 2);
	next = clamp(next, 4u, s->max_exposure);
	if (next == s->exposure)
		return next;
	ret = write_exposure(s, next);
	if (ret)
		return ret;
	s->exposure = next;
	s->ae_wait = 2;
	return next;
}

static int reset_direction(struct device *dev, struct gpio_desc *reset)
{
	struct of_phandle_args gpio;
	struct resource res;
	void __iomem *reg;
	u32 line, offset;
	int ret;

	ret = gpiod_get_direction(reset);
	if (ret != -ENOTSUPP)
		return ret;

	/* gpio-sprd lacks get_direction; mirror its read of the DIR bit. */
	ret = of_parse_phandle_with_args(dev->of_node, "reset-gpios", "#gpio-cells",
					0, &gpio);
	if (ret)
		return ret;
	if (!of_device_is_compatible(gpio.np, "sprd,sc9860-gpio") ||
	    gpio.args_count != 2 || gpio.args[0] >= 256) {
		ret = -ENOTSUPP;
		goto put;
	}
	line = gpio.args[0];
	offset = (line / 16) * 0x80 + 8;
	ret = of_address_to_resource(gpio.np, 0, &res);
	if (ret)
		goto put;
	if (offset + sizeof(u32) > resource_size(&res)) {
		ret = -EINVAL;
		goto put;
	}
	reg = ioremap(res.start + offset, sizeof(u32));
	if (!reg) {
		ret = -ENOMEM;
		goto put;
	}
	ret = !(readl(reg) & BIT(line % 16));
	iounmap(reg);
put:
	of_node_put(gpio.np);
	return ret;
}

static void rail_off(struct sensor_rail *rail)
{
	if (IS_ERR_OR_NULL(rail->reg))
		return;
	if (rail->enabled && regulator_disable(rail->reg))
		pr_err("failed to disable a sensor regulator\n");
	if (rail->changed && regulator_set_voltage(rail->reg, rail->old_uv, rail->old_uv))
		pr_err("failed to restore a sensor regulator to %d uV\n", rail->old_uv);
	regulator_put(rail->reg);
	*rail = (struct sensor_rail){};
}

static int rail_on(struct sensor_rail *rail, struct device *dev, const char *name, int uv)
{
	int ret, step;

	rail->reg = regulator_get_optional(dev, name);
	if (IS_ERR(rail->reg))
		return PTR_ERR(rail->reg);
	rail->old_uv = regulator_get_voltage(rail->reg);
	if (rail->old_uv < 0)
		return rail->old_uv;
	step = regulator_get_linear_step(rail->reg);
	ret = regulator_set_voltage(rail->reg, uv, uv + max(step, 0));
	if (ret)
		return ret;
	rail->changed = true;
	ret = regulator_enable(rail->reg);
	rail->enabled = !ret;
	if (!ret)
		usleep_range(1000, 1500);
	return ret;
}

static int actuator_write(struct i2c_client *client, const u8 *data, int size)
{
	int ret = i2c_master_send(client, data, size);

	return ret == size ? 0 : ret < 0 ? ret : -EIO;
}

static int actuator_read(struct i2c_client *client, u8 reg)
{
	u8 value;
	struct i2c_msg messages[] = {
		{ .addr = client->addr, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = &value },
	};
	int ret = i2c_transfer(client->adapter, messages, ARRAY_SIZE(messages));

	return ret == ARRAY_SIZE(messages) ? value : ret < 0 ? ret : -EIO;
}

static int focus_move(struct w202_stream *s, unsigned int position)
{
	const u8 code[] = { 0x03, position >> 8, position };
	int status, ret;

	if (!s->actuator)
		return -ENODEV;
	if (position > W202_FOCUS_MAX)
		return -ERANGE;
	if (s->focus_position == position)
		return 0;
	ret = read_poll_timeout(actuator_read, status, status < 0 || !(status & BIT(0)),
				1000, 20000, false, s->actuator, 0x05);
	if (ret || status < 0)
		return ret ?: status;
	ret = actuator_write(s->actuator, code, sizeof(code));
	if (!ret)
		s->focus_position = position;
	return ret;
}

static void focus_power_off(struct w202_stream *s)
{
	static const u8 standby[] = { 0x02, 0x01 };

	if (s->actuator) {
		/* Park the lens before removing the motor's supply. */
		if (s->focus_position && !focus_move(s, 0))
			usleep_range(18000, 22000);
		actuator_write(s->actuator, standby, sizeof(standby));
		i2c_unregister_device(s->actuator);
		s->actuator = NULL;
	}
	rail_off(&s->motor_rail);
}

static int focus_power_on(struct w202_stream *s)
{
	/* Mode 2 from the GC13A0 module's factory AW86017CSR library. */
	static const u8 advance[] = { 0xed, 0xab };
	static const u8 sleep[] = { 0x02, 0x01 }, wake_up[] = { 0x02, 0x00 };
	static const u8 slew[] = { 0x06, 0x88, 0x01, 0x24 }, tuning[] = { 0x10, 0x30 };
	struct i2c_client *client;
	int ret, id;

	client = i2c_new_dummy_device(s->power.client->adapter, 0x0c);
	if (IS_ERR(client))
		return PTR_ERR(client);
	s->actuator = client;
	ret = rail_on(&s->motor_rail, &s->power.board->dev, "vddcammot", 2800000);
	if (ret)
		return ret;
	ret = actuator_write(client, advance, sizeof(advance));
	if (ret)
		return ret;
	id = actuator_read(client, 0x00);
	if (id != 0x03)
		return id < 0 ? id : -ENODEV;
	ret = actuator_write(client, sleep, sizeof(sleep));
	if (!ret)
		ret = actuator_write(client, wake_up, sizeof(wake_up));
	if (ret)
		return ret;
	usleep_range(1000, 1500);
	ret = actuator_write(client, slew, sizeof(slew));
	return ret ?: actuator_write(client, tuning, sizeof(tuning));
}

/* The two slots have independent analog/core rails and share the I/O rail. */
static int io_on(struct sensor_power *p)
{
	struct device *dev = &p->board->dev;
	struct device_node *np = of_parse_phandle(dev->of_node, "vddio-supply", 0);
	int ret = 0;

	if (!np)
		return -ENODEV;
	if (io_users) {
		if (np != io_supply)
			ret = -EINVAL;
		of_node_put(np);
	} else {
		ret = rail_on(&io_rail, dev, supplies[0], 1800000);
		if (ret) {
			rail_off(&io_rail);
			of_node_put(np);
		} else {
			io_supply = np;
		}
	}
	if (!ret) {
		io_users++;
		p->io_on = true;
	}
	return ret;
}

static void sensor_power_off(struct sensor_power *p)
{
	if (p->reset_modified)
		gpiod_set_raw_value_cansleep(p->reset, 0);
	if (p->gate_on)
		clk_disable_unprepare(p->gate);
	if (p->clk_on)
		clk_disable_unprepare(p->clk);
	if (p->clock_modified && (clk_set_parent(p->clk, p->old_parent) ||
				  clk_set_rate(p->clk, p->old_rate)))
		pr_err("failed to restore sensor clock\n");
	rail_off(&p->rails[1]);
	rail_off(&p->rails[0]);
	if (p->io_on && !--io_users) {
		rail_off(&io_rail);
		of_node_put(io_supply);
		io_supply = NULL;
	}
	if (!IS_ERR_OR_NULL(p->reset)) {
		if (p->reset_modified && (p->old_direction ? gpiod_direction_input(p->reset) :
		    gpiod_direction_output_raw(p->reset, p->old_reset)))
			pr_err("failed to restore reset GPIO\n");
		gpiod_put(p->reset);
	}
	if (!IS_ERR_OR_NULL(p->parent))
		clk_put(p->parent);
	if (!IS_ERR_OR_NULL(p->gate))
		clk_put(p->gate);
	if (!IS_ERR_OR_NULL(p->clk))
		clk_put(p->clk);
	if (!IS_ERR_OR_NULL(p->client))
		i2c_unregister_device(p->client);
	if (p->board)
		put_device(&p->board->dev);
}

static int sensor_power_on(struct sensor_power *p, const struct sensor *spec, bool report)
{
	struct device_node *np;
	struct device *dev;
	const char *phase = "find sensor slot";
	int ret = -ENODEV;
	u8 hi, lo;

	np = of_find_node_by_path(spec->path);
	if (!np || !of_device_is_compatible(np, spec->compatible)) {
		of_node_put(np);
		return ret;
	}
	p->board = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!p->board)
		return ret;
	dev = &p->board->dev;
	device_lock(dev);
	if (dev->driver) {
		ret = -EBUSY;
		goto out;
	}

	phase = "claim I2C address";
	p->client = i2c_new_dummy_device(p->board->adapter, spec->addr);
	if (IS_ERR(p->client)) {
		ret = PTR_ERR(p->client);
		goto out;
	}

	phase = "acquire clock";
	p->clk = clk_get(dev, "clk_src");
	p->gate = clk_get(dev, "sensor_eb");
	p->parent = clk_get(dev, "clk_96m");
	if (IS_ERR(p->clk) || IS_ERR(p->gate) || IS_ERR(p->parent)) {
		ret = IS_ERR(p->clk) ? PTR_ERR(p->clk) : IS_ERR(p->gate) ? PTR_ERR(p->gate) :
			PTR_ERR(p->parent);
		goto out;
	}
	p->old_rate = clk_get_rate(p->clk);
	p->old_parent = clk_get_parent(p->clk);
	if (!p->old_parent || !p->old_rate) {
		ret = -ENODEV;
		goto out;
	}

	phase = "acquire reset";
	p->reset = gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(p->reset)) {
		ret = PTR_ERR(p->reset);
		goto out;
	}
	phase = "save reset direction";
	ret = reset_direction(dev, p->reset);
	if (ret < 0)
		goto out;
	p->old_direction = ret;
	if (!p->old_direction) {
		p->old_reset = gpiod_get_raw_value_cansleep(p->reset);
		if (p->old_reset < 0) {
			ret = p->old_reset;
			goto out;
		}
	}
	ret = gpiod_direction_output_raw(p->reset, 0);
	if (ret)
		goto out;
	p->reset_modified = true;
	usleep_range(12000, 13000);
	phase = supplies[0];
	ret = io_on(p);
	if (ret)
		goto out;
	phase = supplies[1];
	ret = rail_on(&p->rails[0], dev, supplies[1], spec->core_uv);
	if (ret)
		goto out;
	phase = supplies[2];
	ret = rail_on(&p->rails[1], dev, supplies[2], 2800000);
	if (ret)
		goto out;

	if (spec->reset_before_clock) {
		usleep_range(10000, 11000);
		gpiod_set_raw_value_cansleep(p->reset, 1);
		usleep_range(2000, 2500);
	}
	phase = "configure MCLK";
	ret = clk_set_parent(p->clk, p->parent);
	if (ret)
		goto out;
	p->clock_modified = true;
	ret = clk_set_rate(p->clk, 24000000);
	if (ret)
		goto out;
	if (clk_get_rate(p->clk) != 24000000) {
		ret = -ERANGE;
		goto out;
	}
	ret = clk_prepare_enable(p->clk);
	if (ret)
		goto out;
	p->clk_on = true;
	ret = clk_prepare_enable(p->gate);
	if (ret)
		goto out;
	p->gate_on = true;
	if (!spec->reset_before_clock) {
		usleep_range(11000, 12000);
		gpiod_set_raw_value_cansleep(p->reset, 1);
	}
	usleep_range(6000, 7000);

	phase = "read chip ID";
	ret = read_reg(p->client, spec->id_reg, &hi);
	if (!ret)
		ret = read_reg(p->client, spec->id_reg + 1, &lo);
	if (!ret) {
		u16 id = hi << 8 | lo;

		if (report || id != spec->id)
			pr_info("%s on I2C %d address %#04x: chip ID %#06x (expected %#06x)\n",
				spec->name, i2c_adapter_id(p->board->adapter), spec->addr,
				id, spec->id);
		if (id != spec->id)
			ret = -ENODEV;
	}
out:
	device_unlock(dev);
	if (ret)
		pr_info("%s: %s failed: %d\n", spec->name, phase, ret);
	return ret;
}

static const char *const domains_names[][3] = {
	{ "shutdown_en", "force_shutdown", "camera_power_state" },
	{ "dcam_shutdown_en", "dcam_force_shutdown", "dcam_power_state" },
};
static const char *const mm_clock_names[] = {
	"clk_mm_eb", "clk_ckg_en", "clk_mm_sys_cfg",
	"clk_mm_mtx_data", "clk_mm_mtx_data_en", "clk_blk_cfg_en",
	"sys_cfg_mtx_busmon_en", "sys_mst_busmon_en",
};

static struct {
	struct pd domains[ARRAY_SIZE(domains_names)];
	struct clk *clocks[ARRAY_SIZE(mm_clock_names)];
	unsigned int count, enabled, users;
} media_power;

static void mm_power_off(void)
{
	unsigned int i;

	while (media_power.enabled)
		clk_disable_unprepare(media_power.clocks[--media_power.enabled]);
	for (i = ARRAY_SIZE(media_power.domains); i > 0; i--) {
		restore_field(&media_power.domains[i - 1].force);
		restore_field(&media_power.domains[i - 1].automatic);
	}
	while (media_power.count)
		clk_put(media_power.clocks[--media_power.count]);
	memset(&media_power, 0, sizeof(media_power));
}

static void mm_put(void)
{
	if (!--media_power.users)
		mm_power_off();
}

static int mm_get(bool enable, bool report)
{
	struct device_node *mm;
	unsigned int i, limit = link ? ARRAY_SIZE(mm_clock_names) : 1;
	int ret = 0;

	if (media_power.users) {
		media_power.users++;
		return 0;
	}
	mm = of_find_compatible_node(NULL, NULL, "sprd,qogirn6pro-camsys-domain");
	if (!mm)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(domains_names); i++) {
		struct pd *pd = &media_power.domains[i];
		const char *const *names = domains_names[i];

		ret = get_field(mm, names[0], &pd->automatic);
		if (!ret)
			ret = get_field(mm, names[1], &pd->force);
		if (!ret)
			ret = get_field(mm, names[2], &pd->state);
		if (ret)
			goto out;
		if (report)
			pr_info("%s=%#x (auto=%#x, force=%#x)\n", names[2],
				pd->state.initial, pd->automatic.initial, pd->force.initial);
	}
	if (!enable)
		goto out;
	for (i = 0; i < limit; i++) {
		struct clk *clk = of_clk_get_by_name(mm, mm_clock_names[i]);

		if (IS_ERR(clk)) {
			ret = PTR_ERR(clk);
			pr_err("cannot get %s: %d\n", mm_clock_names[i], ret);
			goto out;
		}
		media_power.clocks[media_power.count++] = clk;
	}
	for (i = 0; i < ARRAY_SIZE(media_power.domains); i++) {
		struct pd *pd = &media_power.domains[i];

		if (pd->state.initial && !wake) {
			ret = -EHOSTDOWN;
			goto out;
		}
		if (wake) {
			ret = power_up(pd);
			if (ret)
				goto out;
		}
	}
	for (i = 0; i < limit; i++) {
		ret = clk_prepare_enable(media_power.clocks[i]);
		if (ret) {
			pr_err("cannot enable %s: %d\n", mm_clock_names[i], ret);
			goto out;
		}
		media_power.enabled++;
	}
	media_power.users++;
out:
	if (!media_power.users)
		mm_power_off();
	of_node_put(mm);
	return ret;
}

static int w202_camera_run(const struct sensor *spec)
{
	struct sensor_power p = {};
	int ret = mm_get(!!spec, true);

	if (ret || !spec)
		return ret;
	ret = sensor_power_on(&p, spec, true);
	if (!ret && link) {
		bool full = spec == &front && front_full;
		bool small = spec == &back && raw;

		ret = w202_csi_probe(p.board->dev.of_node, p.client, spec->lanes,
				     full ? sc520cs_full : spec->mode,
				     full ? ARRAY_SIZE(sc520cs_full) : spec->num_regs,
				     full ? 2592 : small ? 1280 : spec->width,
				     full ? 1944 : small ? 720 : spec->height, frame_sync,
				     spec == &front ? front_bank : 0, test_pattern, raw, dcam_id);
	}
	sensor_power_off(&p);
	mm_put();
	pr_info("%s probe finished: %d\n", spec->name, ret);
	return ret;
}

static struct w202_stream *start_video(bool is_front, bool preview)
{
	const struct sensor *spec = is_front ? &front : &back;
	struct w202_stream *s;
	unsigned int i;
	int ret;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->front = is_front;

	mutex_lock(&capture_lock);
	ret = mm_get(true, false);
	if (ret)
		goto free;
	ret = sensor_power_on(&s->power, spec, false);
	if (ret)
		goto power_off;
	s->wide_preview = !is_front && preview && READ_ONCE(rear_wide);

prepare_csi:
	s->csi = w202_csi_prepare_video(s->power.board->dev.of_node, s->power.client,
					spec->lanes, spec->mode, spec->num_regs,
						s->wide_preview ? W202_REAR_WINDOW_WIDTH : W202_VIDEO_WIDTH,
						s->wide_preview ? W202_REAR_WINDOW_HEIGHT : W202_VIDEO_HEIGHT);
	if (IS_ERR(s->csi)) {
		ret = PTR_ERR(s->csi);
		if (ret == -ENOMEM && s->wide_preview) {
			pr_warn_ratelimited("rear preview: using the smaller sensor window because DMA memory is limited\n");
			s->wide_preview = false;
			goto prepare_csi;
		}
		goto power_off;
	}
	if (preview) {
		for (i = 0; i < 3; i++) {
			ret = exposure_init(s);
			if (!ret || ret != -EIO)
				break;
			usleep_range(2000, 3000);
		}
		if (ret) {
			pr_err("%s: cannot read exposure limits: %d\n", spec->name, ret);
			goto csi_off;
		}
	}
	if (!is_front) {
		ret = focus_power_on(s);
		if (ret) {
			pr_warn_ratelimited("%s: autofocus actuator unavailable: %d\n",
					    spec->name, ret);
			/* Keep rear capture working if the optional actuator fails. */
			if (s->actuator) {
				i2c_unregister_device(s->actuator);
				s->actuator = NULL;
			}
			rail_off(&s->motor_rail);
		}
	}
	ret = w202_csi_enable(s->csi);
	if (ret)
		goto csi_off;
	mutex_unlock(&capture_lock);
	return s;

csi_off:
	focus_power_off(s);
	w202_csi_stop(s->csi);
power_off:
	sensor_power_off(&s->power);
	mm_put();
free:
	mutex_unlock(&capture_lock);
	kfree(s);
	return ERR_PTR(ret);
}

static int capture_video(struct w202_stream *s, void *dst)
{
	return w202_csi_capture(s->csi, dst, s->wide_preview);
}

static void stop_video(struct w202_stream *s)
{
	mutex_lock(&capture_lock);
	focus_power_off(s);
	w202_csi_stop(s->csi);
	sensor_power_off(&s->power);
	mm_put();
	mutex_unlock(&capture_lock);
	kfree(s);
}

static const struct w202_video_ops video_ops = {
	.start = start_video,
	.capture = capture_video,
	.expose = auto_expose,
	.focus = focus_move,
	.stop = stop_video,
};

static int __init w202_camera_id_init(void)
{
	bool is_front = target && !strcmp(target, "front");
	bool is_back = target && !strcmp(target, "back");

	if (!of_machine_is_compatible("sprd,ums9620"))
		return -ENODEV;
	if (target && !is_front && !is_back)
		return -EINVAL;
	if (video) {
		if (test_pattern || dcam_id != -1 || front_full || front_bank)
			return -EINVAL;
		link = wake = frame_sync = raw = true;
		return w202_camera_video_register(!target || is_front, !target || is_back,
						  &video_ops);
	}
	if (front_bank > 2 || dcam_id < -1 || dcam_id > 1 ||
	    (dcam_id >= 0 && !frame_sync) || ((test_pattern || raw) && !frame_sync) ||
	    (raw && test_pattern) || (frame_sync && !link) || (link && !target))
		return -EINVAL;
	return w202_camera_run(!target ? NULL : is_front ? &front : &back);
}

static void __exit w202_camera_id_exit(void)
{
	if (video)
		w202_camera_video_unregister();
	w202_dcam_remove_snapshot();
}

module_init(w202_camera_id_init);
module_exit(w202_camera_id_exit);
MODULE_DESCRIPTION("W202DS camera capture and hardware diagnostics");
MODULE_LICENSE("GPL");
