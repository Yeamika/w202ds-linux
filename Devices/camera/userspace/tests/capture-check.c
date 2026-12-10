// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static void check(int ok, const char *what)
{
	if (!ok) {
		perror(what);
		exit(1);
	}
}

static void ctl(int fd, unsigned long op, void *arg, const char *what)
{
	int ret;

	do {
		ret = ioctl(fd, op, arg);
	} while (ret < 0 && errno == EINTR);
	check(ret == 0, what);
}

int main(int argc, char **argv)
{
	struct v4l2_capability caps = {};
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	struct v4l2_requestbuffers req = {
		.count = 3, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
	};
	struct pollfd pfd = { .events = POLLIN };
	const uint8_t *pixels[3];
	size_t lengths[3];
	unsigned int i, f, frames;
	int type = req.type, ret;
	int fd;
	uint32_t fourcc, last_hash = 0;
	int changes = 0;

	if (argc < 2 || argc > 5 || (argc == 5 && strlen(argv[4]) != 4)) {
		fprintf(stderr, "usage: %s /dev/videoN [frames] [last-frame-file] [fourcc]\n",
			argv[0]);
		return 2;
	}
	frames = argc >= 3 ? strtoul(argv[2], NULL, 10) : 5;
	if (!frames || frames > 1000)
		return 2;
	fd = open(argv[1], O_RDWR | O_NONBLOCK);
	check(fd >= 0, argv[1]);
	pfd.fd = fd;
	ctl(fd, VIDIOC_QUERYCAP, &caps, "VIDIOC_QUERYCAP");
	ctl(fd, VIDIOC_G_FMT, &fmt, "VIDIOC_G_FMT");
	if (argc == 5) {
		const unsigned char *f = (const unsigned char *)argv[4];
		uint32_t requested = v4l2_fourcc(f[0], f[1], f[2], f[3]);

		fmt.fmt.pix.pixelformat = requested;
		ctl(fd, VIDIOC_S_FMT, &fmt, "VIDIOC_S_FMT");
		if (fmt.fmt.pix.pixelformat != requested) {
			fprintf(stderr, "unsupported format: %s\n", argv[4]);
			return 1;
		}
	}
	fourcc = fmt.fmt.pix.pixelformat;
	printf("%s %ux%u %.4s stride=%u size=%u\n", caps.card, fmt.fmt.pix.width,
	       fmt.fmt.pix.height, (const char *)&fourcc, fmt.fmt.pix.bytesperline,
	       fmt.fmt.pix.sizeimage);

	ctl(fd, VIDIOC_REQBUFS, &req, "VIDIOC_REQBUFS");
	if (req.count < 2 || req.count > 3) {
		fprintf(stderr, "unexpected buffer count: %u\n", req.count);
		return 1;
	}
	for (i = 0; i < req.count; i++) {
		struct v4l2_buffer b = { .index = i, .type = req.type, .memory = req.memory };

		ctl(fd, VIDIOC_QUERYBUF, &b, "VIDIOC_QUERYBUF");
		lengths[i] = b.length;
		pixels[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED,
				 fd, b.m.offset);
		check(pixels[i] != MAP_FAILED, "mmap");
		ctl(fd, VIDIOC_QBUF, &b, "VIDIOC_QBUF");
	}
	ctl(fd, VIDIOC_STREAMON, &type, "VIDIOC_STREAMON");
	for (f = 0; f < frames; f++) {
		struct v4l2_buffer b = { .type = req.type, .memory = req.memory };
		uint32_t hash = UINT32_C(2166136261);

		ret = poll(&pfd, 1, 3000);
		if (!ret) {
			fprintf(stderr, "timed out waiting for frame %u\n", f);
			return 1;
		}
		check(ret > 0, "poll");
		ctl(fd, VIDIOC_DQBUF, &b, "VIDIOC_DQBUF");
		if (b.index >= req.count || b.bytesused > lengths[b.index] ||
		    b.flags & V4L2_BUF_FLAG_ERROR || b.bytesused != fmt.fmt.pix.sizeimage ||
		    b.sequence != f) {
			fprintf(stderr, "invalid frame: index=%u bytes=%u flags=%#x seq=%u\n",
				b.index, b.bytesused, b.flags, b.sequence);
			return 1;
		}
		for (i = 0; i < b.bytesused; i++)
			hash = (hash ^ pixels[b.index][i]) * UINT32_C(16777619);
		printf("frame=%u bytes=%u hash=%08" PRIx32 " t=%jd.%06ld\n",
		       b.sequence, b.bytesused, hash, (intmax_t)b.timestamp.tv_sec,
		       (long)b.timestamp.tv_usec);
		if (f && hash != last_hash)
			changes++;
		last_hash = hash;
		if (argc >= 4 && f == frames - 1) {
			FILE *out = fopen(argv[3], "wb");

			check(out != NULL, argv[3]);
			check(fwrite(pixels[b.index], 1, b.bytesused, out) == b.bytesused &&
			      !fclose(out), "write frame");
		}
		if (f + 1 < frames)
			ctl(fd, VIDIOC_QBUF, &b, "VIDIOC_QBUF");
	}
	ctl(fd, VIDIOC_STREAMOFF, &type, "VIDIOC_STREAMOFF");
	for (i = 0; i < req.count; i++)
		munmap((void *)pixels[i], lengths[i]);
	close(fd);
	if (frames > 1 && !changes) {
		fprintf(stderr, "all frames were identical\n");
		return 1;
	}
	return 0;
}
