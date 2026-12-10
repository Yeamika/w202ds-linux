/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef W202_CAMERA_VIDEO_H
#define W202_CAMERA_VIDEO_H

#include <linux/types.h>

#define W202_VIDEO_WIDTH 1280
#define W202_VIDEO_HEIGHT 720
#define W202_VIDEO_STRIDE (W202_VIDEO_WIDTH * 5 / 4)
#define W202_VIDEO_SIZE (W202_VIDEO_STRIDE * W202_VIDEO_HEIGHT)
#define W202_REAR_WINDOW_WIDTH (W202_VIDEO_WIDTH * 3 / 2)
#define W202_REAR_WINDOW_HEIGHT (W202_VIDEO_HEIGHT * 3 / 2)
#define W202_FOCUS_MAX 1023

struct w202_stream;
struct w202_video_ops {
	struct w202_stream *(*start)(bool front, bool preview);
	int (*capture)(struct w202_stream *stream, void *dst);
	int (*expose)(struct w202_stream *stream, unsigned int level, unsigned int *gain);
	int (*focus)(struct w202_stream *stream, unsigned int position);
	void (*stop)(struct w202_stream *stream);
};

int w202_camera_video_register(bool front, bool back,
			       const struct w202_video_ops *ops);
void w202_camera_video_unregister(void);

#endif
