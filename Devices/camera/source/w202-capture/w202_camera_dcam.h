/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef W202_CAMERA_DCAM_H
#define W202_CAMERA_DCAM_H

#include <linux/types.h>

struct w202_dcam;

struct w202_dcam *w202_dcam_open(unsigned int csi, unsigned int input, int id,
				u16 width, u16 height, bool raw, bool continuous);
bool w202_dcam_poll(struct w202_dcam *dcam);
int w202_dcam_result(struct w202_dcam *dcam);
int w202_dcam_capture(struct w202_dcam *dcam, void *dst, bool scale_preview);
void w202_dcam_close(struct w202_dcam *dcam);
void w202_dcam_remove_snapshot(void);

#endif
