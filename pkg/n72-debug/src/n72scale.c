/* SPDX-License-Identifier: MIT */
/*
 * n72scale: exercise the S5L8720 scaler's V4L2 mem2mem device on the iPod
 * touch 2G and check what it produces.
 *
 *   n72scale [-d /dev/videoN] [-s WxH] [-o WxH] [-f srcfmt] [-t dstfmt]
 *            [-7] [-F] [-n jobs] [-w file.raw]
 *
 * Formats: nv12, yuyv, rgb565, xr24 (B,G,R,x in memory). The source is eight
 * vertical colour bars (white, yellow, cyan, green, magenta, red, blue,
 * black at 75 %); the tool samples the centre of each bar in the output and
 * prints the largest difference from what the conversion should give
 * (BT.601 limited range unless -7 for BT.709 and/or -F for full range).
 *
 * Build (static, in the n72-build container):
 *   arm-linux-gnueabi-gcc -static -O2 -o n72scale n72scale.c
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

struct fmt { const char *name; uint32_t fourcc; int yuv; };
static const struct fmt fmts[] = {
	{ "nv12", V4L2_PIX_FMT_NV12, 1 }, { "yuyv", V4L2_PIX_FMT_YUYV, 1 },
	{ "rgb565", V4L2_PIX_FMT_RGB565, 0 }, { "xr24", V4L2_PIX_FMT_XBGR32, 0 },
};

/* 75 % bars, R G B */
static const uint8_t bars[8][3] = {
	{ 191, 191, 191 }, { 191, 191, 0 }, { 0, 191, 191 }, { 0, 191, 0 },
	{ 191, 0, 191 }, { 191, 0, 0 }, { 0, 0, 191 }, { 0, 0, 0 },
};

static int is709, full;

static int clamp8(double v) { return v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5); }

static void rgb2yuv(const uint8_t *c, int *y, int *u, int *v)
{
	double kr = is709 ? 0.2126 : 0.299, kb = is709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
	double r = c[0] / 255.0, g = c[1] / 255.0, b = c[2] / 255.0;
	double Y = kr * r + kg * g + kb * b, U = (b - Y) / (2 * (1 - kb)), V = (r - Y) / (2 * (1 - kr));

	if (full) {
		*y = clamp8(Y * 255); *u = clamp8(U * 255 + 128); *v = clamp8(V * 255 + 128);
	} else {
		*y = clamp8(Y * 219 + 16); *u = clamp8(U * 224 + 128); *v = clamp8(V * 224 + 128);
	}
}

static const struct fmt *find(const char *n)
{
	unsigned int i;

	for (i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
		if (!strcmp(fmts[i].name, n))
			return &fmts[i];
	fprintf(stderr, "unknown format %s\n", n);
	exit(2);
}

static void fill(uint8_t *p, const struct v4l2_pix_format *f)
{
	unsigned int x, y, w = f->width, h = f->height, bpl = f->bytesperline;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			const uint8_t *c = bars[x * 8 / w];
			int Y, U, V;

			rgb2yuv(c, &Y, &U, &V);
			switch (f->pixelformat) {
			case V4L2_PIX_FMT_NV12:
				p[y * bpl + x] = Y;
				if (!(y & 1) && !(x & 1)) {
					p[bpl * h + (y / 2) * bpl + x] = U;
					p[bpl * h + (y / 2) * bpl + x + 1] = V;
				}
				break;
			case V4L2_PIX_FMT_YUYV:
				p[y * bpl + 2 * x] = Y;
				if (!(x & 1)) {
					p[y * bpl + 2 * x + 1] = U;
					p[y * bpl + 2 * x + 3] = V;
				}
				break;
			case V4L2_PIX_FMT_RGB565: {
				uint16_t v = (c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3;

				memcpy(p + y * bpl + 2 * x, &v, 2);
				break;
			}
			default:
				p[y * bpl + 4 * x] = c[2];
				p[y * bpl + 4 * x + 1] = c[1];
				p[y * bpl + 4 * x + 2] = c[0];
				p[y * bpl + 4 * x + 3] = 0xff;
			}
		}
}

/* the output pixel at x,y as three values in the destination's own terms (R,G,B or Y,U,V) */
static void sample(const uint8_t *p, const struct v4l2_pix_format *f, unsigned int x,
		   unsigned int y, int *o)
{
	unsigned int bpl = f->bytesperline, h = f->height;

	switch (f->pixelformat) {
	case V4L2_PIX_FMT_NV12:
		o[0] = p[y * bpl + x];
		o[1] = p[bpl * h + (y / 2) * bpl + (x & ~1)];
		o[2] = p[bpl * h + (y / 2) * bpl + (x & ~1) + 1];
		break;
	case V4L2_PIX_FMT_YUYV:
		o[0] = p[y * bpl + 2 * x];
		o[1] = p[y * bpl + 4 * (x / 2) + 1];
		o[2] = p[y * bpl + 4 * (x / 2) + 3];
		break;
	case V4L2_PIX_FMT_RGB565: {
		uint16_t v;

		memcpy(&v, p + y * bpl + 2 * x, 2);
		o[0] = (v >> 11) * 255 / 31; o[1] = ((v >> 5) & 63) * 255 / 63; o[2] = (v & 31) * 255 / 31;
		break;
	}
	default:
		o[0] = p[y * bpl + 4 * x + 2]; o[1] = p[y * bpl + 4 * x + 1]; o[2] = p[y * bpl + 4 * x];
	}
}

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0) {
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
		exit(1);
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/video0", *dump = NULL;
	const struct fmt *sf = &fmts[0], *df = &fmts[3];
	unsigned int sw = 320, sh = 240, dw = 320, dh = 480, jobs = 1, i, b;
	struct v4l2_format fs = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT }, fd_ = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	struct v4l2_requestbuffers rb;
	struct v4l2_buffer buf;
	uint8_t *sp = MAP_FAILED, *dp = MAP_FAILED;
	struct timespec t0, t1;
	int fd, opt, type, worst = 0;

	while ((opt = getopt(argc, argv, "d:s:o:f:t:7Fn:w:")) != -1) {
		switch (opt) {
		case 'd': dev = optarg; break;
		case 's': sscanf(optarg, "%ux%u", &sw, &sh); break;
		case 'o': sscanf(optarg, "%ux%u", &dw, &dh); break;
		case 'f': sf = find(optarg); break;
		case 't': df = find(optarg); break;
		case '7': is709 = 1; break;
		case 'F': full = 1; break;
		case 'n': jobs = atoi(optarg); break;
		case 'w': dump = optarg; break;
		default: fprintf(stderr, "see the comment at the top of n72scale.c\n"); return 2;
		}
	}
	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}
	fs.fmt.pix.width = sw; fs.fmt.pix.height = sh; fs.fmt.pix.pixelformat = sf->fourcc;
	fd_.fmt.pix.width = dw; fd_.fmt.pix.height = dh; fd_.fmt.pix.pixelformat = df->fourcc;
	/* without the magic the kernel ignores the colorimetry fields */
	fs.fmt.pix.priv = fd_.fmt.pix.priv = V4L2_PIX_FMT_PRIV_MAGIC;
	/* and with the default colorspace it resets the encoding and range */
	fs.fmt.pix.colorspace = fd_.fmt.pix.colorspace =
		is709 ? V4L2_COLORSPACE_REC709 : V4L2_COLORSPACE_SMPTE170M;
	fs.fmt.pix.ycbcr_enc = fd_.fmt.pix.ycbcr_enc = is709 ? V4L2_YCBCR_ENC_709 : V4L2_YCBCR_ENC_601;
	fs.fmt.pix.quantization = fd_.fmt.pix.quantization =
		full ? V4L2_QUANTIZATION_FULL_RANGE : V4L2_QUANTIZATION_LIM_RANGE;
	xioctl(fd, VIDIOC_S_FMT, &fs, "S_FMT out");
	xioctl(fd, VIDIOC_S_FMT, &fd_, "S_FMT cap");
	printf("driver: source ycbcr_enc %u quantization %u colorspace %u; destination %u %u %u\n",
	       fs.fmt.pix.ycbcr_enc, fs.fmt.pix.quantization, fs.fmt.pix.colorspace,
	       fd_.fmt.pix.ycbcr_enc, fd_.fmt.pix.quantization, fd_.fmt.pix.colorspace);
	printf("%s %ux%u (pitch %u, %u bytes) -> %s %ux%u (pitch %u, %u bytes), BT.%s %s range\n",
	       sf->name, fs.fmt.pix.width, fs.fmt.pix.height, fs.fmt.pix.bytesperline, fs.fmt.pix.sizeimage,
	       df->name, fd_.fmt.pix.width, fd_.fmt.pix.height, fd_.fmt.pix.bytesperline,
	       fd_.fmt.pix.sizeimage, is709 ? "709" : "601", full ? "full" : "limited");

	for (type = V4L2_BUF_TYPE_VIDEO_CAPTURE; type <= V4L2_BUF_TYPE_VIDEO_OUTPUT; type++) {
		memset(&rb, 0, sizeof(rb));
		rb.count = 1; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
		xioctl(fd, VIDIOC_REQBUFS, &rb, "REQBUFS");
		memset(&buf, 0, sizeof(buf));
		buf.type = type; buf.memory = V4L2_MEMORY_MMAP;
		xioctl(fd, VIDIOC_QUERYBUF, &buf, "QUERYBUF");
		if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT)
			sp = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
		else
			dp = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
	}
	if (sp == MAP_FAILED || dp == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	fill(sp, &fs.fmt.pix);
	memset(dp, 0x55, fd_.fmt.pix.sizeimage);
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT; xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON out");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE; xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON cap");

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < jobs; i++) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		for (type = V4L2_BUF_TYPE_VIDEO_CAPTURE; type <= V4L2_BUF_TYPE_VIDEO_OUTPUT; type++) {
			memset(&buf, 0, sizeof(buf));
			buf.type = type; buf.memory = V4L2_MEMORY_MMAP;
			buf.bytesused = type == V4L2_BUF_TYPE_VIDEO_OUTPUT ? fs.fmt.pix.sizeimage : 0;
			xioctl(fd, VIDIOC_QBUF, &buf, "QBUF");
		}
		if (poll(&pfd, 1, 2000) <= 0) {
			fprintf(stderr, "job %u: no result within 2 s\n", i);
			return 1;
		}
		for (type = V4L2_BUF_TYPE_VIDEO_CAPTURE; type <= V4L2_BUF_TYPE_VIDEO_OUTPUT; type++) {
			memset(&buf, 0, sizeof(buf));
			buf.type = type; buf.memory = V4L2_MEMORY_MMAP;
			xioctl(fd, VIDIOC_DQBUF, &buf, "DQBUF");
			if (buf.flags & V4L2_BUF_FLAG_ERROR) {
				fprintf(stderr, "job %u: the driver reported an error\n", i);
				return 1;
			}
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("%u job(s), %.2f ms each\n", jobs,
	       ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / jobs);

	for (b = 0; b < 8; b++) {
		unsigned int x = (2 * b + 1) * fd_.fmt.pix.width / 16, y = fd_.fmt.pix.height / 2;
		int got[3], want[3], d, k;

		sample(dp, &fd_.fmt.pix, x, y, got);
		if (df->yuv) {
			rgb2yuv(bars[b], &want[0], &want[1], &want[2]);
		} else if (sf->yuv) {
			/* what the YCbCr the scaler was given means in RGB: the bar itself */
			want[0] = bars[b][0]; want[1] = bars[b][1]; want[2] = bars[b][2];
		} else {
			want[0] = bars[b][0]; want[1] = bars[b][1]; want[2] = bars[b][2];
		}
		for (k = 0; k < 3; k++) {
			d = abs(got[k] - want[k]);
			if (d > worst)
				worst = d;
		}
		printf("bar %u: got %3d %3d %3d, expected %3d %3d %3d\n", b, got[0], got[1], got[2],
		       want[0], want[1], want[2]);
	}
	printf("largest difference %d\n", worst);
	if (dump) {
		int o = open(dump, O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (o >= 0) {
			write(o, dp, fd_.fmt.pix.sizeimage);
			close(o);
		}
	}
	return worst > 12;
}
