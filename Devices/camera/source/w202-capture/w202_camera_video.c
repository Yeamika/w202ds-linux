// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#include "w202_camera_video.h"

#define W202_RAW_FORMAT V4L2_PIX_FMT_SGRBG10P
#define W202_CAPTURE_FPS 30
#define W202_GAIN_ONE 256
#define W202_BLACK 16
#define W202_FOCUS_COARSE 128
#define W202_FOCUS_FINE 32
#define W202_FOCUS_MIN_LIGHT 6
#define W202_FOCUS_SETTLE_FRAMES 5

struct w202_video_buf {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct w202_focus {
	unsigned int position, initial_position, initial_score, baseline;
	unsigned int best_position, best_score, last, settle, drift;
	bool sweeping, fine, confirming, failed;
};

struct w202_video {
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;
	spinlock_t pending_lock;
	struct list_head pending;
	struct work_struct work;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *focus_ctrls[2];
	atomic_t focus_request;
	struct w202_focus focus;
	bool streaming, front, registered, enabled;
	u32 sequence, fourcc;
	unsigned int red_gain, blue_gain;
	u8 *raw;
	const struct w202_video_ops *ops;
	struct w202_stream *stream;
};

static struct w202_video cameras[2] = {
	{ .enabled = true }, { .enabled = true },
};
static DEFINE_MUTEX(camera_gate_lock);
static u8 preview_curve[256];
static bool stats;
module_param(stats, bool, 0644);
MODULE_PARM_DESC(stats, "Log sampled preview luma, exposure and white balance");

static unsigned int video_stride(u32 fourcc)
{
	return fourcc == W202_RAW_FORMAT ? W202_VIDEO_STRIDE : W202_VIDEO_WIDTH * 2;
}

static unsigned int video_size(const struct w202_video *cam)
{
	return video_stride(cam->fourcc) * W202_VIDEO_HEIGHT;
}

static unsigned int sample_preview(struct w202_video *cam)
{
	unsigned int r_sum = 0, g_sum = 0, b_sum = 0, luma = 0, count = 0, y, x;

	/* Measure the center of the image using one complete Bayer cell per tile. */
	for (y = 48; y < W202_VIDEO_HEIGHT - 48; y += 16) {
		const u8 *top = cam->raw + y * W202_VIDEO_STRIDE;
		const u8 *bottom = top + W202_VIDEO_STRIDE;

		for (x = 80; x < W202_VIDEO_WIDTH - 80; x += 16) {
			unsigned int i = x * 5 / 4;
			unsigned int r = max((int)top[i + 1] - W202_BLACK, 0);
			unsigned int b = max((int)bottom[i] - W202_BLACK, 0);
			unsigned int g = max((top[i] + bottom[i + 1]) / 2 - W202_BLACK, 0);
			unsigned int v = max(g, max(r, b));
			unsigned int low = min(g, min(r, b));

			luma += (r + 2 * g + b) / 4;
			count++;
			/* Exclude clipped, dark and strongly colored samples from AWB. */
			if (low < 8 || v > 225 || v > 4 * low)
				continue;
			r_sum += r;
			g_sum += g;
			b_sum += b;
		}
	}
	if (g_sum && r_sum && b_sum) {
		unsigned int r = clamp(g_sum * W202_GAIN_ONE / r_sum, 128u, 768u);
		unsigned int b = clamp(g_sum * W202_GAIN_ONE / b_sum, 128u, 768u);

		cam->red_gain = (cam->red_gain * 3 + r + 2) / 4;
		cam->blue_gain = (cam->blue_gain * 3 + b + 2) / 4;
	}
	return DIV_ROUND_CLOSEST(luma, count);
}

static int focus_sample(const u8 *p)
{
	const int stride = 2 * W202_VIDEO_STRIDE;

	return (*p + p[2] + p[stride] + p[stride + 2] + 2) / 4;
}

static unsigned int focus_score(const u8 *raw)
{
	unsigned int edges = 0, light = 0, y, x;
	const int stride = W202_VIDEO_STRIDE;

	/* Average green pixels before measuring edges, to suppress sensor noise. */
	for (y = 160; y < W202_VIDEO_HEIGHT - 160; y += 8) {
		for (x = 240; x < W202_VIDEO_WIDTH - 240; x += 8) {
			const u8 *p = raw + y * stride + x * 5 / 4;
			int pixel = focus_sample(p);
			int edge = abs(2 * pixel - focus_sample(p - 5) - focus_sample(p + 5)) +
				   abs(2 * pixel - focus_sample(p - 4 * stride) -
				       focus_sample(p + 4 * stride));

			edge = max(edge - 3, 0);
			edges += edge * edge / 16;
			light += max(pixel - W202_BLACK, 0);
		}
	}
	return div_u64(4096ull * edges, max(light, 1u));
}

static void focus_step_to(struct w202_video *cam, unsigned int position)
{
	struct w202_focus *af = &cam->focus;
	int ret;

	if (position == af->position)
		return;
	ret = cam->ops->focus(cam->stream, position);
	if (ret) {
		af->failed = true;
		if (ret != -ENODEV)
			pr_warn_ratelimited("%s: lens movement failed: %d\n",
					    cam->vdev.name, ret);
		return;
	}
	af->position = position;
	/* Discard frames exposed while the actuator is moving. */
	af->settle = W202_FOCUS_SETTLE_FRAMES;
}

static void w202_focus_frame(struct w202_video *cam, unsigned int level, u32 seq)
{
	struct w202_focus *af = &cam->focus;
	int request = atomic_read(&cam->focus_request);
	unsigned int score, position;

	if (af->failed)
		return;
	if (request >= 0) {
		af->sweeping = false;
		af->confirming = false;
		af->baseline = af->drift = 0;
		focus_step_to(cam, request);
		if (READ_ONCE(stats) && cam->raw && seq % 15 == 0)
			pr_info("%s manual focus=%u score=%u\n",
				cam->vdev.name, af->position, focus_score(cam->raw));
		return;
	}
	if (!cam->raw)
		return;
	if (af->settle) {
		af->settle--;
		return;
	}
	if (level < W202_FOCUS_MIN_LIGHT) {
		if (af->sweeping || af->confirming) {
			focus_step_to(cam, af->initial_position);
			af->sweeping = false;
			af->confirming = false;
		}
		af->baseline = af->drift = 0;
		return;
	}

	if (!af->sweeping && !af->confirming && seq % 5)
		return;
	score = focus_score(cam->raw);
	if (af->confirming) {
		af->confirming = false;
		if ((u64)score * 4 >= (u64)af->best_score * 3) {
			af->baseline = score;
			if (READ_ONCE(stats))
				pr_info("%s focus locked=%u score=%u initial=%u\n",
					cam->vdev.name, af->position, score, af->initial_score);
		} else {
			/* A persistent drop from the measured peak will trigger a new sweep. */
			af->baseline = af->best_score;
			if (READ_ONCE(stats))
				pr_info("%s focus unconfirmed=%u score=%u peak=%u\n",
					cam->vdev.name, af->position, score, af->best_score);
		}
		return;
	}
	if (!af->sweeping) {
		/* Refocus after a sustained change in central detail. */
		if (af->baseline && score * 4 >= af->baseline * 3 &&
		    score * 4 <= af->baseline * 5) {
			af->drift = 0;
			return;
		}
		if (af->baseline && ++af->drift < 3)
			return;
		if (score < 16) {
			if (READ_ONCE(stats) && seq % 30 == 0)
				pr_info("%s insufficient detail for focus: score=%u luma=%u\n",
					cam->vdev.name, score, level);
			return;
		}
		af->drift = 0;
		af->best_score = af->initial_score = score;
		af->best_position = af->initial_position = af->position;
		af->sweeping = true;
		af->fine = false;
		af->last = W202_FOCUS_MAX;
		if (af->position) {
			focus_step_to(cam, 0);
			return;
		}
	}

	if (READ_ONCE(stats))
		pr_info("%s focus=%u score=%u luma=%u\n",
			cam->vdev.name, af->position, score, level);
	if (score > af->best_score) {
		af->best_position = af->position;
		af->best_score = score;
	}
	if (af->position < af->last) {
		position = af->position + (af->fine ? W202_FOCUS_FINE : W202_FOCUS_COARSE);
		focus_step_to(cam, min(position, af->last));
		return;
	}
	if (!af->fine) {
		position = af->best_position;
		af->fine = true;
		af->last = min(position + 2 * W202_FOCUS_FINE, (unsigned int)W202_FOCUS_MAX);
		focus_step_to(cam, max(position, 2u * W202_FOCUS_FINE) - 2 * W202_FOCUS_FINE);
		return;
	}

	/* Keep the old position when the scene offers no clear improvement. */
	if (af->best_score * 100 < af->initial_score * 105) {
		af->best_position = af->initial_position;
		af->best_score = af->initial_score;
	}
	focus_step_to(cam, af->best_position);
	af->sweeping = false;
	af->confirming = !af->failed;
}

static u8 preview_channel(u8 value, unsigned int gain)
{
	unsigned int linear = max((int)value - W202_BLACK, 0) * gain;

	return preview_curve[min(linear >> 8, 255u)];
}

static void w202_yuyv(const struct w202_video *cam, u8 *dst)
{
	const unsigned int stride = W202_VIDEO_WIDTH * 2;
	const u8 *raw = cam->raw;
	unsigned int y, x, p;

	/* Each 2x2 GRBG cell provides one R, one B and two G samples.
	 * Apply white balance and a display curve before the BT.601 matrix.
	 */
	for (y = 0; y < W202_VIDEO_HEIGHT; y += 2) {
		const u8 *row0 = raw + y * W202_VIDEO_STRIDE;
		const u8 *row1 = row0 + W202_VIDEO_STRIDE;
		u8 *out = dst + y * stride;

		for (x = 0; x < W202_VIDEO_WIDTH; x += 4, row0 += 5, row1 += 5) {
			for (p = 0; p < 4; p += 2, out += 4) {
				int r = preview_channel(row0[p + 1], cam->red_gain);
				int b = preview_channel(row1[p], cam->blue_gain);
				int g0 = preview_channel(row0[p], W202_GAIN_ONE);
				int g1 = preview_channel(row1[p + 1], W202_GAIN_ONE);
				int g = (g0 + g1 + 1) / 2;
				int y_rb = 66 * r + 25 * b + 128;
				int luma = ((y_rb + 129 * g) >> 8) + 16;
				int cb = (-38 * r - 74 * g + 112 * b + 128) >> 8;
				int cr = (112 * r - 94 * g - 18 * b + 128) >> 8;
				int headroom = 255 - min(min(row0[p], row0[p + 1]),
							 min(row1[p], row1[p + 1]));

				/* White balance gives clipped white areas a tint. Fade
				 * chroma to neutral as all four samples approach clipping.
				 */
				if (headroom < 32) {
					cb = cb * headroom / 32;
					cr = cr * headroom / 32;
				}

				out[0] = ((y_rb + 129 * g0) >> 8) + 16;
				out[1] = cb + 128;
				out[2] = luma;
				out[3] = cr + 128;
				out[stride] = luma;
				out[stride + 1] = cb + 128;
				out[stride + 2] = ((y_rb + 129 * g1) >> 8) + 16;
				out[stride + 3] = cr + 128;
			}
		}
	}
}

static void w202_video_work(struct work_struct *work)
{
	struct w202_video *cam = container_of(work, struct w202_video, work);
	struct w202_video_buf *buf;
	struct vb2_buffer *vb;
	void *dst;
	int ret;

	for (;;) {
		unsigned int level = 0;

		spin_lock(&cam->pending_lock);
		buf = list_first_entry_or_null(&cam->pending, struct w202_video_buf, list);
		if (!cam->streaming || !buf) {
			spin_unlock(&cam->pending_lock);
			return;
		}
		list_del(&buf->list);
		spin_unlock(&cam->pending_lock);

		vb = &buf->vb.vb2_buf;
		dst = vb2_plane_vaddr(vb, 0);
		ret = dst ? cam->ops->capture(cam->stream, cam->raw ?: dst) : -EFAULT;
		buf->vb.field = V4L2_FIELD_NONE;
		buf->vb.sequence = cam->sequence++;
		vb->timestamp = ktime_get_ns();
		if (!ret && cam->raw) {
			unsigned int gain;
			int exposure;

			level = sample_preview(cam);
			exposure = cam->ops->expose(cam->stream, level, &gain);

			if (exposure < 0)
				pr_warn_ratelimited("%s: cannot adjust exposure: %d\n",
						    cam->vdev.name, exposure);
			else if (READ_ONCE(stats) && buf->vb.sequence % 5 == 0)
				pr_info("%s frame=%u luma=%u exposure=%d gain=%u R=%u B=%u\n",
					cam->vdev.name, buf->vb.sequence, level, exposure,
					gain, cam->red_gain, cam->blue_gain);
			w202_yuyv(cam, dst);
		}
		if (!ret && !cam->front)
			w202_focus_frame(cam, level, buf->vb.sequence);
		vb2_set_plane_payload(vb, 0, ret ? 0 : video_size(cam));
		vb2_buffer_done(vb, ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
		if (ret) {
			pr_err_ratelimited("%s: capture failed: %d\n", cam->vdev.name, ret);
			vb2_queue_error(&cam->queue);
			return;
		}
	}
}

static int w202_queue_setup(struct vb2_queue *q, unsigned int *nbufs,
			    unsigned int *nplanes, unsigned int sizes[],
			    struct device *alloc_devs[])
{
	struct w202_video *cam = vb2_get_drv_priv(q);
	unsigned int size = video_size(cam);

	if (*nplanes)
		return *nplanes == 1 && sizes[0] >= size ? 0 : -EINVAL;
	*nplanes = 1;
	sizes[0] = size;
	return 0;
}

static int w202_buf_prepare(struct vb2_buffer *vb)
{
	struct w202_video *cam = vb2_get_drv_priv(vb->vb2_queue);

	return vb2_plane_size(vb, 0) >= video_size(cam) ? 0 : -EINVAL;
}

static void w202_buf_queue(struct vb2_buffer *vb)
{
	struct w202_video *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct w202_video_buf *buf = container_of(to_vb2_v4l2_buffer(vb),
						 struct w202_video_buf, vb);

	spin_lock(&cam->pending_lock);
	list_add_tail(&buf->list, &cam->pending);
	if (cam->streaming)
		schedule_work(&cam->work);
	spin_unlock(&cam->pending_lock);
}

static void w202_return_buffers(struct w202_video *cam, enum vb2_buffer_state state)
{
	struct w202_video_buf *buf, *next;

	list_for_each_entry_safe(buf, next, &cam->pending, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int w202_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct w202_video *cam = vb2_get_drv_priv(q);
	int ret = -ENOMEM;

	if (!cam->enabled) {
		ret = -EACCES;
		goto fail;
	}
	if (cam->fourcc != W202_RAW_FORMAT) {
		cam->raw = vmalloc(W202_VIDEO_SIZE);
		if (!cam->raw)
			goto fail;
	}
	cam->red_gain = cam->blue_gain = W202_GAIN_ONE;
	cam->stream = cam->ops->start(cam->front, !!cam->raw);
	if (IS_ERR(cam->stream)) {
		ret = PTR_ERR(cam->stream);
		cam->stream = NULL;
		goto fail;
	}
	cam->focus = (struct w202_focus){ .settle = 16 };
	spin_lock(&cam->pending_lock);
	cam->sequence = 0;
	cam->streaming = true;
	schedule_work(&cam->work);
	spin_unlock(&cam->pending_lock);
	return 0;
fail:
	vfree(cam->raw);
	cam->raw = NULL;
	w202_return_buffers(cam, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void w202_stop_capture(struct w202_video *cam)
{
	spin_lock(&cam->pending_lock);
	cam->streaming = false;
	spin_unlock(&cam->pending_lock);
	cancel_work_sync(&cam->work);
	if (cam->stream) {
		cam->ops->stop(cam->stream);
		cam->stream = NULL;
	}
	w202_return_buffers(cam, VB2_BUF_STATE_ERROR);
	vfree(cam->raw);
	cam->raw = NULL;
}

static void w202_stop_streaming(struct vb2_queue *q)
{
	w202_stop_capture(vb2_get_drv_priv(q));
}

static int w202_set_enabled(const char *value, const struct kernel_param *param)
{
	struct w202_video *cam = param->arg;
	bool enabled;
	int ret;

	ret = kstrtobool(value, &enabled);
	if (ret)
		return ret;

	mutex_lock(&camera_gate_lock);
	if (cam->registered) {
		mutex_lock(&cam->lock);
		WRITE_ONCE(cam->enabled, enabled);
		if (!enabled && vb2_is_streaming(&cam->queue)) {
			/* Existing clients must end the failed stream before restarting. */
			vb2_queue_error(&cam->queue);
			w202_stop_capture(cam);
		}
		mutex_unlock(&cam->lock);
	} else {
		WRITE_ONCE(cam->enabled, enabled);
	}
	mutex_unlock(&camera_gate_lock);
	return 0;
}

static int w202_get_enabled(char *buf, const struct kernel_param *param)
{
	const struct w202_video *cam = param->arg;

	return scnprintf(buf, PAGE_SIZE, "%c\n", READ_ONCE(cam->enabled) ? 'Y' : 'N');
}

static const struct kernel_param_ops w202_gate_ops = {
	.set = w202_set_enabled,
	.get = w202_get_enabled,
};

module_param_cb(rear_enabled, &w202_gate_ops, &cameras[0], 0644);
MODULE_PARM_DESC(rear_enabled, "Allow rear camera capture; disabling stops an active stream");
module_param_cb(front_enabled, &w202_gate_ops, &cameras[1], 0644);
MODULE_PARM_DESC(front_enabled, "Allow front camera capture; disabling stops an active stream");

static const struct vb2_ops queue_ops = {
	.queue_setup = w202_queue_setup,
	.buf_prepare = w202_buf_prepare,
	.buf_queue = w202_buf_queue,
	.start_streaming = w202_start_streaming,
	.stop_streaming = w202_stop_streaming,
};

static int w202_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	struct w202_video *cam = video_drvdata(file);

	strscpy(cap->driver, "w202-camera", sizeof(cap->driver));
	strscpy(cap->card, video_devdata(file)->name, sizeof(cap->card));
	strscpy(cap->bus_info, cam->front ? "platform:w202-camera:front" :
					     "platform:w202-camera:rear",
		sizeof(cap->bus_info));
	return 0;
}

static int w202_enum_input(struct file *file, void *priv, struct v4l2_input *in)
{
	struct w202_video *cam = video_drvdata(file);

	if (in->index)
		return -EINVAL;
	strscpy(in->name, cam->front ? "Front camera" : "Rear camera", sizeof(in->name));
	in->type = V4L2_INPUT_TYPE_CAMERA;
	return 0;
}

static int w202_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int w202_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int w202_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *fmt)
{
	if (fmt->index > 1)
		return -EINVAL;
	fmt->pixelformat = fmt->index ? W202_RAW_FORMAT : V4L2_PIX_FMT_YUYV;
	return 0;
}

static void w202_fill_fmt(struct v4l2_format *fmt, u32 fourcc)
{
	bool raw = fourcc == W202_RAW_FORMAT;
	unsigned int stride = video_stride(fourcc);

	fmt->fmt.pix = (struct v4l2_pix_format) {
		.width = W202_VIDEO_WIDTH,
		.height = W202_VIDEO_HEIGHT,
		.pixelformat = fourcc,
		.field = V4L2_FIELD_NONE,
		.bytesperline = stride,
		.sizeimage = stride * W202_VIDEO_HEIGHT,
		.colorspace = raw ? V4L2_COLORSPACE_RAW : V4L2_COLORSPACE_SRGB,
		.ycbcr_enc = raw ? V4L2_YCBCR_ENC_DEFAULT : V4L2_YCBCR_ENC_601,
		.quantization = raw ? V4L2_QUANTIZATION_DEFAULT : V4L2_QUANTIZATION_LIM_RANGE,
		.xfer_func = raw ? V4L2_XFER_FUNC_NONE : V4L2_XFER_FUNC_SRGB,
	};
}

static int w202_g_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct w202_video *cam = video_drvdata(file);

	w202_fill_fmt(fmt, cam->fourcc);
	return 0;
}

static int w202_try_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	w202_fill_fmt(fmt, fmt->fmt.pix.pixelformat == W202_RAW_FORMAT ?
			   W202_RAW_FORMAT : V4L2_PIX_FMT_YUYV);
	return 0;
}

static int w202_s_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct w202_video *cam = video_drvdata(file);

	if (vb2_is_busy(&cam->queue))
		return -EBUSY;
	w202_try_fmt(file, priv, fmt);
	cam->fourcc = fmt->fmt.pix.pixelformat;
	return 0;
}

static int w202_enum_framesizes(struct file *file, void *priv,
			       struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index || (fsize->pixel_format != W202_RAW_FORMAT &&
			    fsize->pixel_format != V4L2_PIX_FMT_YUYV))
		return -EINVAL;
	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = W202_VIDEO_WIDTH;
	fsize->discrete.height = W202_VIDEO_HEIGHT;
	return 0;
}

static int w202_enum_intervals(struct file *file, void *priv,
			       struct v4l2_frmivalenum *interval)
{
	if (interval->index || interval->width != W202_VIDEO_WIDTH ||
	    interval->height != W202_VIDEO_HEIGHT ||
	    (interval->pixel_format != W202_RAW_FORMAT &&
	     interval->pixel_format != V4L2_PIX_FMT_YUYV))
		return -EINVAL;
	interval->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	interval->discrete.numerator = 1;
	interval->discrete.denominator = W202_CAPTURE_FPS;
	return 0;
}

static int w202_g_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
	parm->parm.capture.timeperframe = (struct v4l2_fract){ 1, W202_CAPTURE_FPS };
	return 0;
}

static int w202_streamon(struct file *file, void *priv, enum v4l2_buf_type type)
{
	struct w202_video *cam = video_drvdata(file);

	return cam->enabled ? vb2_ioctl_streamon(file, priv, type) : -EACCES;
}

static const struct v4l2_ioctl_ops video_ioctls = {
	.vidioc_querycap = w202_querycap,
	.vidioc_enum_input = w202_enum_input,
	.vidioc_g_input = w202_g_input,
	.vidioc_s_input = w202_s_input,
	.vidioc_enum_fmt_vid_cap = w202_enum_fmt,
	.vidioc_enum_framesizes = w202_enum_framesizes,
	.vidioc_enum_frameintervals = w202_enum_intervals,
	.vidioc_g_parm = w202_g_parm,
	.vidioc_g_fmt_vid_cap = w202_g_fmt,
	.vidioc_try_fmt_vid_cap = w202_try_fmt,
	.vidioc_s_fmt_vid_cap = w202_s_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = w202_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations video_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

static int w202_set_focus(struct v4l2_ctrl *ctrl)
{
	struct w202_video *cam = container_of(ctrl->handler, struct w202_video, ctrl_handler);

	atomic_set(&cam->focus_request, ctrl->val ? -1 : cam->focus_ctrls[1]->val);
	return 0;
}

static const struct v4l2_ctrl_ops focus_ops = {
	.s_ctrl = w202_set_focus,
};

static int w202_focus_register(struct w202_video *cam)
{
	v4l2_ctrl_handler_init(&cam->ctrl_handler, ARRAY_SIZE(cam->focus_ctrls));
	cam->focus_ctrls[0] = v4l2_ctrl_new_std(&cam->ctrl_handler, &focus_ops,
					      V4L2_CID_FOCUS_AUTO, 0, 1, 1, 1);
	cam->focus_ctrls[1] = v4l2_ctrl_new_std(&cam->ctrl_handler, &focus_ops,
					      V4L2_CID_FOCUS_ABSOLUTE, 0, W202_FOCUS_MAX, 1, 0);
	if (cam->ctrl_handler.error)
		return cam->ctrl_handler.error;
	v4l2_ctrl_auto_cluster(ARRAY_SIZE(cam->focus_ctrls), cam->focus_ctrls, 0, false);
	atomic_set(&cam->focus_request, -1);
	cam->vdev.ctrl_handler = &cam->ctrl_handler;
	return 0;
}

static int w202_video_register(struct w202_video *cam, bool front,
			       const struct w202_video_ops *ops)
{
	int ret;

	mutex_init(&cam->lock);
	spin_lock_init(&cam->pending_lock);
	INIT_LIST_HEAD(&cam->pending);
	INIT_WORK(&cam->work, w202_video_work);
	cam->ops = ops;
	cam->front = front;
	cam->fourcc = V4L2_PIX_FMT_YUYV;
	strscpy(cam->v4l2.name, front ? "w202-camera-front" : "w202-camera-rear",
		sizeof(cam->v4l2.name));
	ret = v4l2_device_register(NULL, &cam->v4l2);
	if (ret)
		return ret;
	cam->queue = (struct vb2_queue) {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.io_modes = VB2_MMAP,
		.drv_priv = cam,
		.buf_struct_size = sizeof(struct w202_video_buf),
		.ops = &queue_ops,
		.mem_ops = &vb2_vmalloc_memops,
		.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC,
		.lock = &cam->lock,
	};
	ret = vb2_queue_init(&cam->queue);
	if (ret)
		goto unregister;
	cam->vdev = (struct video_device) {
		.v4l2_dev = &cam->v4l2,
		.fops = &video_fops,
		.ioctl_ops = &video_ioctls,
		.release = video_device_release_empty,
		.lock = &cam->lock,
		.queue = &cam->queue,
		.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING,
	};
	strscpy(cam->vdev.name, front ? "W202DS front camera" : "W202DS rear camera",
		sizeof(cam->vdev.name));
	video_set_drvdata(&cam->vdev, cam);
	if (!front) {
		ret = w202_focus_register(cam);
		if (ret)
			goto free_controls;
	}
	ret = video_register_device(&cam->vdev, VFL_TYPE_VIDEO, -1);
	if (!ret) {
		cam->registered = true;
		return 0;
	}
free_controls:
	if (!front)
		v4l2_ctrl_handler_free(&cam->ctrl_handler);
	vb2_queue_release(&cam->queue);
unregister:
	v4l2_device_unregister(&cam->v4l2);
	return ret;
}

static void w202_video_unregister_all(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cameras); i++) {
		struct w202_video *cam = &cameras[i];

		if (!cam->registered)
			continue;
		vb2_video_unregister_device(&cam->vdev);
		if (!cam->front)
			v4l2_ctrl_handler_free(&cam->ctrl_handler);
		v4l2_device_unregister(&cam->v4l2);
		cam->registered = false;
	}
}

int w202_camera_video_register(bool front, bool back, const struct w202_video_ops *ops)
{
	unsigned int i;
	int ret = 0;

	mutex_lock(&camera_gate_lock);
	for (i = 0; i < ARRAY_SIZE(preview_curve); i++)
		preview_curve[i] = int_sqrt(i * 255);
	if (back) {
		ret = w202_video_register(&cameras[0], false, ops);
		if (ret)
			goto out;
	}
	if (front) {
		ret = w202_video_register(&cameras[1], true, ops);
		if (ret)
			w202_video_unregister_all();
	}
out:
	mutex_unlock(&camera_gate_lock);
	return ret;
}

void w202_camera_video_unregister(void)
{
	mutex_lock(&camera_gate_lock);
	w202_video_unregister_all();
	mutex_unlock(&camera_gate_lock);
}
