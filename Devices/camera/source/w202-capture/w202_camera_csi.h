/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef W202_CAMERA_CSI_H
#define W202_CAMERA_CSI_H

#include <linux/types.h>

struct device_node;
struct i2c_client;
struct w202_csi;

struct sensor_reg {
	u16 addr;
	u8 val;
};

int w202_sensor_write(struct i2c_client *client, u16 reg, u8 val);
int w202_csi_probe(struct device_node *sensor, struct i2c_client *client,
		   unsigned int lanes, const struct sensor_reg *mode,
		   unsigned int num_regs, u16 width, u16 height, bool frame_sync,
		   unsigned int bank, bool test_pattern, bool raw, int dcam_id);
struct w202_csi *w202_csi_prepare_video(struct device_node *sensor, struct i2c_client *client,
					unsigned int lanes, const struct sensor_reg *mode,
					unsigned int num_regs, u16 width, u16 height);
int w202_csi_enable(struct w202_csi *csi);
int w202_csi_capture(struct w202_csi *csi, void *dst, bool scale_preview);
void w202_csi_stop(struct w202_csi *csi);

#endif
