// SPDX-License-Identifier: GPL-2.0
/*
 * n72shell: put a test picture on the display's second RGB layer through
 * its own DRM device (n72-clcd-shell), to see how the hardware blends it
 * over whatever layer 0 shows. Nothing can read the blended picture back:
 * somebody has to look at the screen.
 *
 *   n72shell [--format argb8888|argb4444|argb1555] [seconds] [cfg mode]...
 *
 * Shows the picture for the given time (default 10 s). Each further pair
 * is a value for the driver's shell_cfg and shell_mode parameters (the
 * layer's configuration word and its bits in register 0x10); the picture
 * is shown once with each pair, with the pair's number as a row of white
 * squares at the bottom. Without pairs the driver's current values are
 * used. iOS's values are 0x310700 and 0x300.
 *
 * The picture, in eight bands of 60 lines from the top:
 *   0  white with alpha 0        invisible if alpha is honoured and straight
 *   1  opaque red
 *   2  green, alpha 0 to 255 from left to right, colour not scaled (straight)
 *   3  green, alpha 0 to 255, colour scaled by alpha (premultiplied)
 *   4  blue at alpha 128, straight (0, 0, 255)
 *   5  blue at alpha 128, premultiplied (0, 0, 128)
 *   6  opaque black and white squares
 *   7  nothing (all zero), with the squares that number the pair
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#define W 320
#define H 480

static int open_shell(void)
{
	char path[32], name[32];
	int i, fd;

	for (i = 0; i < 8; i++) {
		struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(name, 0, sizeof(name));
		if (!ioctl(fd, DRM_IOCTL_VERSION, &v) && !strcmp(name, "n72-clcd-shell")) {
			printf("layer 1 is %s\n", path);
			return fd;
		}
		close(fd);
	}
	fprintf(stderr, "no n72-clcd-shell device\n");
	exit(1);
}

static void set_param(const char *name, const char *val)
{
	char path[96];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/module/n72_clcd/parameters/%s", name);
	f = fopen(path, "w");
	if (!f || fputs(val, f) < 0) {
		perror(path);
		exit(1);
	}
	fclose(f);
}

static void put_px(void *row, int x, uint32_t fmt, unsigned a, unsigned r, unsigned g, unsigned b)
{
	if (fmt == DRM_FORMAT_ARGB8888) {
		((uint32_t *)row)[x] = (a << 24) | (r << 16) | (g << 8) | b;
	} else if (fmt == DRM_FORMAT_ARGB4444) {
		((uint16_t *)row)[x] = ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
	} else {
		((uint16_t *)row)[x] = ((a >= 128 ? 1u : 0u) << 15) | ((r >> 3) << 10) |
				       ((g >> 3) << 5) | (b >> 3);
	}
}

static void draw(uint8_t *fb, unsigned pitch, uint32_t fmt, int number)
{
	int x, y, i;

	for (y = 0; y < H; y++) {
		void *row = fb + y * pitch;

		for (x = 0; x < W; x++) {
			unsigned a = x * 255 / (W - 1);

			switch (y / 60) {
			case 0: put_px(row, x, fmt, 0, 255, 255, 255); break;
			case 1: put_px(row, x, fmt, 255, 255, 0, 0); break;
			case 2: put_px(row, x, fmt, a, 0, 255, 0); break;
			case 3: put_px(row, x, fmt, a, 0, a, 0); break;
			case 4: put_px(row, x, fmt, 128, 0, 0, 255); break;
			case 5: put_px(row, x, fmt, 128, 0, 0, 128); break;
			case 6:
				if ((x / 20 + y / 20) & 1)
					put_px(row, x, fmt, 255, 255, 255, 255);
				else
					put_px(row, x, fmt, 255, 0, 0, 0);
				break;
			default:
				put_px(row, x, fmt, 0, 0, 0, 0);
				break;
			}
		}
	}
	for (i = 0; i < number; i++)
		for (y = 440; y < 460; y++)
			for (x = 10 + 30 * i; x < 30 + 30 * i; x++)
				put_px(fb + y * pitch, x, fmt, 255, 255, 255, 255);
}

static uint32_t parse_fmt(const char *s)
{
	if (!strcmp(s, "argb8888"))
		return DRM_FORMAT_ARGB8888;
	if (!strcmp(s, "argb4444"))
		return DRM_FORMAT_ARGB4444;
	if (!strcmp(s, "argb1555"))
		return DRM_FORMAT_ARGB1555;
	fprintf(stderr, "unknown format '%s' (expected argb8888, argb4444, argb1555)\n", s);
	exit(1);
}

int main(int argc, char **argv)
{
	uint32_t fmt = DRM_FORMAT_ARGB8888;
	int argi = 1, secs, npairs, n;
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo mode;
	struct drm_mode_create_dumb cd = { .width = W, .height = H, .bpp = 32 };
	struct drm_mode_map_dumb md = { 0 };
	struct drm_mode_fb_cmd2 f = { .width = W, .height = H };
	struct drm_mode_crtc set = { 0 };
	uint32_t crtc, connector;
	uint8_t *fb;
	int fd;

	if (argi + 1 < argc && (!strcmp(argv[argi], "--format") || !strcmp(argv[argi], "-f"))) {
		fmt = parse_fmt(argv[argi + 1]);
		argi += 2;
	}
	cd.bpp = fmt == DRM_FORMAT_ARGB8888 ? 32 : 16;
	f.pixel_format = fmt;
	secs = argi < argc ? atoi(argv[argi]) : 10;
	if (argi < argc)
		argi++;
	npairs = (argc - argi) / 2;
	fd = open_shell();

	res.crtc_id_ptr = (uintptr_t)&crtc;
	res.count_crtcs = 1;
	res.connector_id_ptr = (uintptr_t)&connector;
	res.count_connectors = 1;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_crtcs) {
		perror("resources");
		return 1;
	}
	/* asked without room for modes first: only that call makes the kernel
	 * probe the connector and fill its mode list */
	conn.connector_id = connector;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || !conn.count_modes) {
		fprintf(stderr, "connector: %s, %u modes\n", strerror(errno), conn.count_modes);
		return 1;
	}
	memset(&conn, 0, sizeof(conn));
	conn.connector_id = connector;
	conn.modes_ptr = (uintptr_t)&mode;
	conn.count_modes = 1;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || !conn.count_modes) {
		fprintf(stderr, "connector modes: %s\n", strerror(errno));
		return 1;
	}
	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
		perror("dumb buffer");
		return 1;
	}
	f.handles[0] = cd.handle;
	f.pitches[0] = cd.pitch;
	md.handle = cd.handle;
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f) || ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
		perror("framebuffer");
		return 1;
	}
	fb = mmap(0, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	if (fb == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	for (n = 0; n < (npairs ? npairs : 1); n++) {
		if (npairs) {
			set_param("shell_cfg", argv[argi + 2 * n]);
			set_param("shell_mode", argv[argi + 1 + 2 * n]);
			printf("pair %d: cfg %s mode %s\n", n + 1, argv[argi + 2 * n],
			       argv[argi + 1 + 2 * n]);
		}
		draw(fb, cd.pitch, fmt, npairs ? n + 1 : 0);
		memset(&set, 0, sizeof(set));
		set.crtc_id = crtc;
		set.fb_id = f.fb_id;
		set.set_connectors_ptr = (uintptr_t)&connector;
		set.count_connectors = 1;
		set.mode = mode;
		set.mode_valid = 1;
		if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
			perror("SETCRTC");
			return 1;
		}
		fflush(stdout);
		sleep(secs);
		/* off again: the next enable takes the next pair of values */
		memset(&set, 0, sizeof(set));
		set.crtc_id = crtc;
		if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set))
			perror("SETCRTC off");
		usleep(300000);
	}
	return 0;
}
