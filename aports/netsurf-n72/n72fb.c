/*
 * libnsfb surface for the N72 (iPod touch 2G): Linux fbdev (/dev/fb0, the
 * n72-clcd layer 0) plus the touch screen as an absolute pointer.
 *
 * Registers as "linux" (NSFB_SURFACE_LINUX), which libnsfb 3.11 no longer
 * ships. Phase 0 only: the real N72 front end replaces this.
 *
 *   N72_FB     framebuffer device (default /dev/fb0)
 *   N72_TOUCH  touch evdev node (set by n72-ui for applications; default:
 *              the first device named "Zephyr2" or "n72-ui touch")
 *
 * Drawing goes to a buffer in RAM; update() copies the damaged rows to the
 * framebuffer, so a half-drawn picture is never seen.
 *
 * Licenced under the MIT License, like the rest of libnsfb.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "libnsfb.h"
#include "libnsfb_plot.h"
#include "libnsfb_event.h"

#include "nsfb.h"
#include "surface.h"
#include "plot.h"

struct n72fb {
	int fb_fd;
	uint8_t *fb;		/* mapped framebuffer */
	size_t fb_len;
	int fb_stride;
	int touch_fd;
	int ax_min, ax_max, ay_min, ay_max;
	int x, y;		/* last finger position, in pixels */
	int nx, ny;		/* position being assembled until SYN */
	int down;		/* BTN_TOUCH state reported */
	int want_down;		/* BTN_TOUCH state being assembled */
	/* events waiting to be handed out, one per input() call */
	nsfb_event_t q[8];
	int qn, qi;
};

static int find_touch(char *out, size_t len)
{
	DIR *d = opendir("/dev/input");
	struct dirent *de;
	int found = 0;

	if (d == NULL)
		return 0;
	while (!found && (de = readdir(d)) != NULL) {
		char path[64], name[64] = "";
		int fd;

		if (strncmp(de->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
		close(fd);
		if (!strcmp(name, "n72-ui touch") || !strcmp(name, "Zephyr2")) {
			snprintf(out, len, "%s", path);
			found = 1;
		}
	}
	closedir(d);
	return found;
}

static int n72_defaults(nsfb_t *nsfb)
{
	const char *dev = getenv("N72_FB");
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	struct n72fb *s = calloc(1, sizeof(*s));

	if (s == NULL)
		return -1;
	s->touch_fd = -1;
	s->fb_fd = open(dev ? dev : "/dev/fb0", O_RDWR | O_CLOEXEC);
	if (s->fb_fd < 0 ||
	    ioctl(s->fb_fd, FBIOGET_VSCREENINFO, &var) ||
	    ioctl(s->fb_fd, FBIOGET_FSCREENINFO, &fix)) {
		perror("n72fb: framebuffer");
		if (s->fb_fd >= 0)
			close(s->fb_fd);
		free(s);
		return -1;
	}
	s->fb_stride = fix.line_length;
	s->fb_len = (size_t)fix.line_length * var.yres_virtual;
	nsfb->surface_priv = s;
	nsfb->width = var.xres;
	nsfb->height = var.yres;
	/* n72-clcd layer 0 is XRGB8888 */
	nsfb->format = var.bits_per_pixel == 16 ? NSFB_FMT_RGB565 : NSFB_FMT_XRGB8888;
	select_plotters(nsfb);
	return 0;
}

static int n72_initialise(nsfb_t *nsfb)
{
	struct n72fb *s = nsfb->surface_priv;
	const char *touch = getenv("N72_TOUCH");
	char found[64];
	size_t size;

	if (s == NULL)
		return -1;
	s->fb = mmap(NULL, s->fb_len, PROT_READ | PROT_WRITE, MAP_SHARED, s->fb_fd, 0);
	if (s->fb == MAP_FAILED) {
		perror("n72fb: mmap");
		s->fb = NULL;
		return -1;
	}
	nsfb->linelen = (nsfb->width * nsfb->bpp) / 8;
	size = (size_t)nsfb->linelen * nsfb->height;
	nsfb->ptr = calloc(1, size);
	if (nsfb->ptr == NULL)
		return -1;

	if (touch == NULL && find_touch(found, sizeof(found)))
		touch = found;
	if (touch != NULL)
		s->touch_fd = open(touch, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (s->touch_fd >= 0) {
		struct input_absinfo ai;

		s->ax_min = 0; s->ax_max = nsfb->width - 1;
		s->ay_min = 0; s->ay_max = nsfb->height - 1;
		if (!ioctl(s->touch_fd, EVIOCGABS(ABS_X), &ai) && ai.maximum > ai.minimum) {
			s->ax_min = ai.minimum; s->ax_max = ai.maximum;
			s->nx = ai.value;
		}
		if (!ioctl(s->touch_fd, EVIOCGABS(ABS_Y), &ai) && ai.maximum > ai.minimum) {
			s->ay_min = ai.minimum; s->ay_max = ai.maximum;
			s->ny = ai.value;
		}
	} else {
		fprintf(stderr, "n72fb: no touch device\n");
	}
	return 0;
}

static int n72_geometry(nsfb_t *nsfb, int width, int height,
			enum nsfb_format_e format)
{
	/* the panel's size is the only one there is */
	(void)width; (void)height;
	if (format != NSFB_FMT_ANY && format != nsfb->format)
		return -1;
	return 0;
}

static int n72_finalise(nsfb_t *nsfb)
{
	struct n72fb *s = nsfb->surface_priv;

	if (s != NULL) {
		if (s->fb)
			munmap(s->fb, s->fb_len);
		if (s->fb_fd >= 0)
			close(s->fb_fd);
		if (s->touch_fd >= 0)
			close(s->touch_fd);
		free(s);
		nsfb->surface_priv = NULL;
	}
	free(nsfb->ptr);
	nsfb->ptr = NULL;
	return 0;
}

static int scale(int v, int min, int max, int size)
{
	int p = (int)(((long long)(v - min) * (size - 1)) / (max - min));

	return p < 0 ? 0 : p >= size ? size - 1 : p;
}

static void push(struct n72fb *s, const nsfb_event_t *ev)
{
	if (s->qn < (int)(sizeof(s->q) / sizeof(s->q[0])))
		s->q[s->qn++] = *ev;
}

/* read what the touch device has; queue pointer events per SYN_REPORT */
static void read_touch(nsfb_t *nsfb, struct n72fb *s)
{
	struct input_event ie[32];
	ssize_t n;
	int i;

	while ((n = read(s->touch_fd, ie, sizeof(ie))) > 0) {
		for (i = 0; i < (int)(n / sizeof(ie[0])); i++) {
			nsfb_event_t ev;

			if (ie[i].type == EV_ABS && ie[i].code == ABS_X)
				s->nx = ie[i].value;
			else if (ie[i].type == EV_ABS && ie[i].code == ABS_Y)
				s->ny = ie[i].value;
			else if (ie[i].type == EV_KEY && ie[i].code == BTN_TOUCH)
				s->want_down = ie[i].value != 0;
			else if (ie[i].type == EV_SYN && ie[i].code == SYN_REPORT) {
				int x = scale(s->nx, s->ax_min, s->ax_max, nsfb->width);
				int y = scale(s->ny, s->ay_min, s->ay_max, nsfb->height);

				if (x != s->x || y != s->y || (s->want_down && !s->down)) {
					s->x = x; s->y = y;
					ev.type = NSFB_EVENT_MOVE_ABSOLUTE;
					ev.value.vector.x = x;
					ev.value.vector.y = y;
					ev.value.vector.z = 0;
					push(s, &ev);
				}
				if (s->want_down != s->down) {
					s->down = s->want_down;
					ev.type = s->down ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP;
					ev.value.keycode = NSFB_KEY_MOUSE_1;
					push(s, &ev);
				}
			}
		}
	}
}

static bool n72_input(nsfb_t *nsfb, nsfb_event_t *event, int timeout)
{
	struct n72fb *s = nsfb->surface_priv;
	struct pollfd pfd;

	if (s == NULL)
		return false;
	if (s->qi < s->qn) {
		*event = s->q[s->qi++];
		return true;
	}
	s->qi = s->qn = 0;
	if (s->touch_fd < 0) {
		if (timeout != 0)
			poll(NULL, 0, timeout < 0 ? -1 : timeout);
		event->type = NSFB_EVENT_CONTROL;
		event->value.controlcode = NSFB_CONTROL_TIMEOUT;
		return true;
	}
	pfd.fd = s->touch_fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, timeout) <= 0) {
		event->type = NSFB_EVENT_CONTROL;
		event->value.controlcode = NSFB_CONTROL_TIMEOUT;
		return true;
	}
	read_touch(nsfb, s);
	if (s->qn == 0) {
		event->type = NSFB_EVENT_NONE;
		return true;
	}
	*event = s->q[s->qi++];
	return true;
}

static int n72_update(nsfb_t *nsfb, nsfb_bbox_t *box)
{
	struct n72fb *s = nsfb->surface_priv;
	int y0, y1, x0, x1, bpp = nsfb->bpp / 8, y;

	if (s == NULL || s->fb == NULL)
		return -1;
	x0 = box->x0 < 0 ? 0 : box->x0;
	y0 = box->y0 < 0 ? 0 : box->y0;
	x1 = box->x1 > nsfb->width ? nsfb->width : box->x1;
	y1 = box->y1 > nsfb->height ? nsfb->height : box->y1;
	for (y = y0; y < y1; y++)
		memcpy(s->fb + (size_t)y * s->fb_stride + x0 * bpp,
		       nsfb->ptr + (size_t)y * nsfb->linelen + x0 * bpp,
		       (size_t)(x1 - x0) * bpp);
	return 0;
}

const nsfb_surface_rtns_t n72fb_rtns = {
	.defaults = n72_defaults,
	.initialise = n72_initialise,
	.finalise = n72_finalise,
	.input = n72_input,
	.geometry = n72_geometry,
	.update = n72_update,
};

NSFB_SURFACE_DEF(linux, NSFB_SURFACE_LINUX, &n72fb_rtns)
