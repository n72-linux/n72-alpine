// SPDX-License-Identifier: MIT
/*
 * n72-player FILE: play a video and its sound on the iPod touch 2G, on the
 * display's video layer, under the launcher's playback controls.
 *
 * GStreamer (playbin) picks the hardware decoders (H.264 v4l2slh264dec,
 * MPEG-4/H.263 v4l2mpeg4dec/v4l2h263dec); the pictures come to an appsink
 * at their time and go to the video layer here (the n72-clcd KMS overlay
 * plane that takes NV12: scaled and colour-converted by the controller).
 * Upright, a decoded picture is shown where it is (its dma-buf imported);
 * turned for landscape, it is copied a quarter turn into one of two
 * buffers of our own (the controller cannot turn pictures, nor can the
 * hardware scaler on this chip). Sound goes to ALSA's default.
 *
 * n72-player [--audio URI] [--title TITLE] FILE|URI: with --audio, the
 * sound comes from that stream (YouTube's separate audio), in the same
 * pipeline and clock; FILE|URI may be sound only.
 *
 * Control: datagrams to the abstract socket "@n72-player" (n72-ui):
 *   play | pause | toggle | seek MS | skip +-MS | rot 0|90|270 | bg | fg | quit
 *   status -> "playing|paused|ended POS_MS DUR_MS ROT BG VIDEO\nTITLE"
 * bg: in the background (Home with sound playing): the picture off the
 * screen and the video decoder fed nothing, the sound going on; fg: the
 * pictures back from where the sound is. BG is 1 while in the background,
 * VIDEO 1 if there are pictures at all.
 * ROT is the screen's turn as LVGL counts it (90: the iPod lies on its
 * right side, home button right... see n72-ui's rotation), which the
 * picture follows. N72_PLAYER_ROT sets the starting one.
 */
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/inotify.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <gst/allocators/gstdmabuf.h>
#include <glib-unix.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#define SOCK_NAME "n72-player"

static GstElement *pipe_;
static GstElement *asink, *adec;	/* ALSA's sink; the --audio stream's decoder */
static GMainLoop *loop;
static gboolean ended;
static volatile int rot;		/* 0, 90, 270 */
static char title[128];
static volatile gboolean hidden;	/* in the background: nothing on the screen */

/* ------------------------------------------------------------ display */

static int drm = -1;
static uint32_t plane_id, crtc_id;
/* the plane's "rotation" property (the display turns the picture), 0 if none */
static uint32_t rot_prop;
static uint64_t rot_set;		/* its value now */
static int scr_w = 320, scr_h = 480;
static GMutex show_mx;
static GstSample *shown;		/* the sample on screen (held while it is) */

/* dma-bufs of decoded pictures, imported once each */
#define NIMPORT 16
static struct { int fd; uint32_t fb, handle; } imp[NIMPORT];
static int nimp;

/* our own buffers, for turned pictures */
static struct {
	uint32_t handle, fb, pitch;
	uint8_t *map;
	size_t size;
	int w, h;		/* picture size */
} dumb[2];
static int dumb_cur;
static uint8_t *stage;		/* a cached copy of the plane being turned */
static size_t stage_size;

static bool drm_open(void)
{
	char path[32];
	int i;

	for (i = 0; i < 8; i++) {
		drmVersionPtr v;
		drmModePlaneResPtr pr;
		drmModeResPtr res;
		uint32_t k;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		drm = open(path, O_RDWR | O_CLOEXEC);
		if (drm < 0)
			continue;
		v = drmGetVersion(drm);
		if (!v || strcmp(v->name, "n72-clcd")) {
			if (v)
				drmFreeVersion(v);
			close(drm);
			drm = -1;
			continue;
		}
		drmFreeVersion(v);
		drmSetClientCap(drm, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
		res = drmModeGetResources(drm);
		if (!res || res->count_crtcs < 1)
			break;
		crtc_id = res->crtcs[0];
		{
			drmModeCrtcPtr c = drmModeGetCrtc(drm, crtc_id);

			if (c && c->mode_valid) {
				scr_w = c->mode.hdisplay;
				scr_h = c->mode.vdisplay;
			}
			if (c)
				drmModeFreeCrtc(c);
		}
		drmModeFreeResources(res);
		pr = drmModeGetPlaneResources(drm);
		for (k = 0; pr && k < pr->count_planes && !plane_id; k++) {
			drmModePlanePtr p = drmModeGetPlane(drm, pr->planes[k]);
			uint32_t f;

			for (f = 0; p && f < p->count_formats; f++)
				if (p->formats[f] == DRM_FORMAT_NV12)
					plane_id = p->plane_id;
			if (p && plane_id == p->plane_id) {
				drmModeObjectPropertiesPtr op =
					drmModeObjectGetProperties(drm, plane_id, DRM_MODE_OBJECT_PLANE);
				uint32_t q;

				for (q = 0; op && q < op->count_props; q++) {
					drmModePropertyPtr pp = drmModeGetProperty(drm, op->props[q]);

					if (pp && !strcmp(pp->name, "rotation")) {
						rot_prop = pp->prop_id;
						rot_set = op->prop_values[q];
					}
					if (pp)
						drmModeFreeProperty(pp);
				}
				if (op)
					drmModeFreeObjectProperties(op);
			}
			if (p)
				drmModeFreePlane(p);
		}
		if (pr)
			drmModeFreePlaneResources(pr);
		if (plane_id != 0) {
			FILE *f = fopen("/sys/devices/platform/display-subsystem/bg_color", "w");

			if (f) {
				fputs("0x000000\n", f);
				fclose(f);
			}
		}
		return plane_id != 0;
	}
	fprintf(stderr, "n72-player: no n72-clcd video plane\n");
	return false;
}

static void dumb_free(int i)
{
	struct drm_mode_destroy_dumb d = { .handle = dumb[i].handle };

	if (!dumb[i].handle)
		return;
	drmModeRmFB(drm, dumb[i].fb);
	munmap(dumb[i].map, dumb[i].size);
	drmIoctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
	memset(&dumb[i], 0, sizeof(dumb[i]));
}

/* An NV12 buffer of w x h (even sizes). */
static bool dumb_get(int i, int w, int h)
{
	struct drm_mode_create_dumb c = { .width = (w + 15) & ~15, .height = h * 3 / 2, .bpp = 8 };
	struct drm_mode_map_dumb m = { 0 };
	uint32_t hs[4], ps[4], os[4] = { 0 };

	if (dumb[i].handle && dumb[i].w == w && dumb[i].h == h)
		return true;
	dumb_free(i);
	if (drmIoctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &c))
		return false;
	m.handle = c.handle;
	dumb[i].handle = c.handle;
	dumb[i].pitch = c.pitch;
	dumb[i].size = c.size;
	if (drmIoctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &m))
		goto fail;
	dumb[i].map = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, m.offset);
	if (dumb[i].map == MAP_FAILED)
		goto fail;
	hs[0] = hs[1] = c.handle;
	ps[0] = ps[1] = c.pitch;
	os[1] = c.pitch * h;
	if (drmModeAddFB2(drm, w, h, DRM_FORMAT_NV12, hs, ps, os, &dumb[i].fb, 0))
		goto fail;
	dumb[i].w = w;
	dumb[i].h = h;
	return true;
fail:
	if (dumb[i].map && dumb[i].map != MAP_FAILED)
		munmap(dumb[i].map, c.size);
	dumb[i].map = NULL;
	{
		struct drm_mode_destroy_dumb d = { .handle = c.handle };

		drmIoctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
	}
	memset(&dumb[i], 0, sizeof(dumb[i]));
	return false;
}

static void imports_clear(void)
{
	int i;

	for (i = 0; i < nimp; i++) {
		struct drm_gem_close gc = { .handle = imp[i].handle };

		drmModeRmFB(drm, imp[i].fb);
		drmIoctl(drm, DRM_IOCTL_GEM_CLOSE, &gc);
	}
	nimp = 0;
}

/* A framebuffer on a decoded picture's dma-buf; 0 if it cannot be one. */
static uint32_t import_fb(GstBuffer *b, const GstVideoInfo *vi)
{
	GstVideoMeta *vm = gst_buffer_get_video_meta(b);
	GstMemory *mem;
	uint32_t hs[4] = { 0 }, ps[4] = { 0 }, os[4] = { 0 }, h;
	gsize skip;
	int fd, i;

	if (gst_buffer_n_memory(b) != 1)
		return 0;
	mem = gst_buffer_peek_memory(b, 0);
	if (!gst_is_dmabuf_memory(mem))
		return 0;
	fd = gst_dmabuf_memory_get_fd(mem);
	gst_memory_get_sizes(mem, &skip, NULL);
	for (i = 0; i < nimp; i++)
		if (imp[i].fd == fd)
			return imp[i].fb;
	if (nimp == NIMPORT)
		imports_clear();
	if (drmPrimeFDToHandle(drm, fd, &h))
		return 0;
	hs[0] = hs[1] = h;
	for (i = 0; i < 2; i++) {
		ps[i] = vm ? vm->stride[i] : GST_VIDEO_INFO_PLANE_STRIDE(vi, i);
		os[i] = skip + (vm ? vm->offset[i] : GST_VIDEO_INFO_PLANE_OFFSET(vi, i));
	}
	imp[nimp].fd = fd;
	imp[nimp].handle = h;
	if (drmModeAddFB2(drm, GST_VIDEO_INFO_WIDTH(vi), GST_VIDEO_INFO_HEIGHT(vi),
			  DRM_FORMAT_NV12, hs, ps, os, &imp[nimp].fb, 0)) {
		struct drm_gem_close gc = { .handle = h };

		drmIoctl(drm, DRM_IOCTL_GEM_CLOSE, &gc);
		return 0;
	}
	return imp[nimp++].fb;
}

/*
 * 4x4 bytes transposed: rows a, b, c, d (little-endian words) in, col[k]
 * = (a_k, b_k, c_k, d_k) out. Masks, shifts and halfword packs (ARMv6
 * PKHBT/PKHTB), not 16 byte extractions: ~3x fewer instructions.
 */
static inline void tr4(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t col[4])
{
	uint32_t t0 = (a & 0x00ff00ff) | (b & 0x00ff00ff) << 8;		/* a0 b0 a2 b2 */
	uint32_t t1 = (a >> 8 & 0x00ff00ff) | (b & 0xff00ff00);		/* a1 b1 a3 b3 */
	uint32_t t2 = (c & 0x00ff00ff) | (d & 0x00ff00ff) << 8;		/* c0 d0 c2 d2 */
	uint32_t t3 = (c >> 8 & 0x00ff00ff) | (d & 0xff00ff00);		/* c1 d1 c3 d3 */

	col[0] = (t0 & 0xffff) | t2 << 16;
	col[1] = (t1 & 0xffff) | t3 << 16;
	col[2] = t0 >> 16 | (t2 & 0xffff0000);
	col[3] = t1 >> 16 | (t3 & 0xffff0000);
}

/* source rows a tile: their cache lines serve 8 column steps before going */
#define TURN_TILE 32

/*
 * The source rows a tile of dst columns x0..x1 reads, copied from the
 * decoder's uncached buffer @unc into the cached @stage (same layout) in
 * bursts (memcpy), just before the tile is turned: still in the cache then.
 */
static void stage_rows(uint8_t *stage, const uint8_t *unc, int sp, int h, int r, int x0, int x1)
{
	int a = r == 90 ? x0 : h - x1, n = x1 - x0;

	memcpy(stage + (size_t)a * sp, unc + (size_t)a * sp, (size_t)n * sp);
}

/*
 * A quarter turn of an 8-bit plane (w x h, multiples of 4) into a h x w
 * one. r 90: dst[y][x] = src[x][w-1-y]; r 270: dst[y][x] = src[h-1-x][y]
 * (the picture turns with the screen: LVGL's rotation). The source is the
 * decoder's (uncached), staged a tile at a time; dst is the display's
 * (write-combined): a 640x360 picture in ~3.5 ms plus ~2 for the staging.
 */
static void turn8(uint8_t *dst, int dp, const uint8_t *unc, uint8_t *src, int sp, int w, int h, int r)
{
	int x0, x, y, j;

	for (x0 = 0; x0 < h; x0 += TURN_TILE) {
		int x1 = x0 + TURN_TILE < h ? x0 + TURN_TILE : h;

		stage_rows(src, unc, sp, h, r, x0, x1);

		for (y = 0; y < w; y += 4)
			for (x = x0; x < x1; x += 4) {
				uint32_t col[4];

				if (r == 90) {
					const uint8_t *p = src + x * sp + (w - 4 - y);

					tr4(*(const uint32_t *)p, *(const uint32_t *)(p + sp),
					    *(const uint32_t *)(p + 2 * sp), *(const uint32_t *)(p + 3 * sp), col);
					for (j = 0; j < 4; j++)
						*(uint32_t *)(dst + (y + j) * dp + x) = col[3 - j];
				} else {
					const uint8_t *p = src + (h - 1 - x) * sp + y;

					tr4(*(const uint32_t *)p, *(const uint32_t *)(p - sp),
					    *(const uint32_t *)(p - 2 * sp), *(const uint32_t *)(p - 3 * sp), col);
					for (j = 0; j < 4; j++)
						*(uint32_t *)(dst + (y + j) * dp + x) = col[j];
				}
			}
	}
}

/* The same for the 16-bit (Cb, Cr) plane: w x h pairs, even sizes. */
static void turn16(uint8_t *dst, int dp, const uint8_t *unc, uint8_t *src, int sp, int w, int h, int r)
{
	int x0, x, y;

	for (x0 = 0; x0 < h; x0 += TURN_TILE) {
		int x1 = x0 + TURN_TILE < h ? x0 + TURN_TILE : h;

		stage_rows(src, unc, sp, h, r, x0, x1);

		for (y = 0; y < w; y += 2)
			for (x = x0; x < x1; x += 2) {
				uint32_t s0, s1;

				if (r == 90) {
					int c = (w - 2 - y) * 2;

					s0 = *(const uint32_t *)(src + x * sp + c);
					s1 = *(const uint32_t *)(src + (x + 1) * sp + c);
					*(uint32_t *)(dst + y * dp + x * 2) = (s0 >> 16) | (s1 & 0xffff0000);
					*(uint32_t *)(dst + (y + 1) * dp + x * 2) = (s0 & 0xffff) | s1 << 16;
				} else {
					s0 = *(const uint32_t *)(src + (h - 1 - x) * sp + y * 2);
					s1 = *(const uint32_t *)(src + (h - 2 - x) * sp + y * 2);
					*(uint32_t *)(dst + y * dp + x * 2) = (s0 & 0xffff) | s1 << 16;
					*(uint32_t *)(dst + (y + 1) * dp + x * 2) = (s0 >> 16) | (s1 & 0xffff0000);
				}
			}
	}
}

/*
 * The picture's layout from its caps: plain NV12, or DMA_DRM caps
 * (memory:DMABuf, drm-format NV12) as the V4L2 decoders give when asked
 * for dma-bufs; false for anything else.
 */
static gboolean nv12_info(GstCaps *caps, GstVideoInfo *vi)
{
	if (gst_video_is_dma_drm_caps(caps)) {
		GstVideoInfoDmaDrm d;

		if (!gst_video_info_dma_drm_from_caps(&d, caps) || d.drm_fourcc != DRM_FORMAT_NV12 ||
		    d.drm_modifier != DRM_FORMAT_MOD_LINEAR)
			return FALSE;
		return gst_video_info_dma_drm_to_video_info(&d, vi) &&
		       GST_VIDEO_INFO_FORMAT(vi) == GST_VIDEO_FORMAT_NV12;
	}
	return gst_video_info_from_caps(vi, caps) && GST_VIDEO_INFO_FORMAT(vi) == GST_VIDEO_FORMAT_NV12;
}

/* Show @s (NULL: the one on screen again, after a turn). */
static void show(GstSample *s)
{
	GstVideoInfo vi;
	GstBuffer *b;
	uint32_t fb = 0;
	int w, h, pw, ph, r = rot, dw, dh, sw = 0, sh = 0;

	g_mutex_lock(&show_mx);
	if (hidden) {
		/* (a picture still on its way when it went to the background) */
		if (s)
			gst_sample_unref(s);
		g_mutex_unlock(&show_mx);
		return;
	}
	if (!s)
		s = shown ? gst_sample_ref(shown) : NULL;
	if (!s || !nv12_info(gst_sample_get_caps(s), &vi)) {
		if (s)
			gst_sample_unref(s);
		g_mutex_unlock(&show_mx);
		return;
	}
	b = gst_sample_get_buffer(s);
	w = GST_VIDEO_INFO_WIDTH(&vi);
	h = GST_VIDEO_INFO_HEIGHT(&vi);
	if (rot_prop) {
		/*
		 * The display turns it (the video plane's rotation: DRM's 90 is
		 * counter-clockwise, as LVGL's 90 puts the top at the panel's
		 * left): the decoder's buffer as it is, as upright.
		 */
		uint64_t want = r == 90 ? DRM_MODE_ROTATE_90 : r == 270 ? DRM_MODE_ROTATE_270
								    : DRM_MODE_ROTATE_0;

		if (want != rot_set &&
		    !drmModeObjectSetProperty(drm, plane_id, DRM_MODE_OBJECT_PLANE, rot_prop, want))
			rot_set = want;
		if (want != rot_set)
			goto cpu;
		fb = import_fb(b, &vi);
		if (fb) {
			pw = r ? h : w;		/* as it lies on the panel */
			ph = r ? w : h;
			sw = w;			/* the buffer's own */
			sh = h;
			goto place;
		}
		if (r)
			goto cpu;
	}
cpu:
	if (rot_prop && rot_set != DRM_MODE_ROTATE_0 &&
	    !drmModeObjectSetProperty(drm, plane_id, DRM_MODE_OBJECT_PLANE, rot_prop,
				      DRM_MODE_ROTATE_0))
		rot_set = DRM_MODE_ROTATE_0;	/* (the turn below is ours) */
	if (r && (w & 3 || h & 3))
		r = 0;		/* (sizes the block turn cannot take: upright) */
	if (r) {
		GstVideoFrame f;

		if (dumb_get(dumb_cur, h, w) && gst_video_frame_map(&f, &vi, b, GST_MAP_READ)) {
			int d = dumb_cur;

			int sy = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
			int sc = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 1);

			size_t ysz = (size_t)sy * h;

			/*
			 * Into the display's buffer directly; the source staged
			 * in cached memory a tile at a time (turn8/turn16).
			 */
			if (stage_size < ysz) {
				free(stage);
				stage_size = ysz;
				stage = malloc(stage_size);
			}
			if (stage) {
				turn8(dumb[d].map, dumb[d].pitch, GST_VIDEO_FRAME_PLANE_DATA(&f, 0),
				      stage, sy, w, h, r);
				turn16(dumb[d].map + dumb[d].pitch * w, dumb[d].pitch,
				       GST_VIDEO_FRAME_PLANE_DATA(&f, 1), stage, sc, w / 2, h / 2, r);
			}
			gst_video_frame_unmap(&f);
			fb = dumb[d].fb;
			dumb_cur ^= 1;
		}
		pw = h;
		ph = w;
	} else {
		fb = import_fb(b, &vi);
		if (!fb) {
			/* not a dma-buf: copy it into one of ours */
			GstVideoFrame f;

			if (dumb_get(dumb_cur, w, h) && gst_video_frame_map(&f, &vi, b, GST_MAP_READ)) {
				int d = dumb_cur, p, y;

				for (p = 0; p < 2; p++)
					for (y = 0; y < (p ? h / 2 : h); y++)
						memcpy(dumb[d].map + (p ? dumb[d].pitch * h : 0) +
						       y * dumb[d].pitch,
						       (uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(&f, p) +
						       y * GST_VIDEO_FRAME_PLANE_STRIDE(&f, p), w);
				gst_video_frame_unmap(&f);
				fb = dumb[d].fb;
				dumb_cur ^= 1;
			}
		}
		pw = w;
		ph = h;
	}
	if (!fb) {
		gst_sample_unref(s);
		g_mutex_unlock(&show_mx);
		return;
	}
place:
	/* as large as fits, centred (square pixels) */
	if ((int64_t)pw * scr_h > (int64_t)ph * scr_w) {
		dw = scr_w;
		dh = (int)((int64_t)ph * scr_w / pw) & ~1;
	} else {
		dh = scr_h;
		dw = (int)((int64_t)pw * scr_h / ph) & ~1;
	}
	if (!sw) {
		sw = pw;
		sh = ph;
	}
	if (drmModeSetPlane(drm, plane_id, crtc_id, fb, 0, (scr_w - dw) / 2, (scr_h - dh) / 2,
			    dw, dh, 0, 0, (uint32_t)sw << 16, (uint32_t)sh << 16))
		fprintf(stderr, "n72-player: set plane: %s\n", strerror(errno));
	/* the update has been taken: the picture before is free */
	if (shown && shown != s)
		gst_sample_unref(shown);
	else if (shown == s)
		gst_sample_unref(s);	/* (the ref taken for a re-show) */
	shown = s;
	g_mutex_unlock(&show_mx);
}

static GstFlowReturn on_sample(GstAppSink *sink, gpointer ud)
{
	GstSample *s = gst_app_sink_pull_sample(sink);

	(void)ud;
	if (s)
		show(s);
	return GST_FLOW_OK;
}

static GstFlowReturn on_preroll(GstAppSink *sink, gpointer ud)
{
	GstSample *s = gst_app_sink_pull_preroll(sink);

	(void)ud;
	if (s)
		show(s);
	return GST_FLOW_OK;
}

/* ------------------------------------------------------------ control */

static int sock = -1;

static gint64 pos_ms(gboolean dur)
{
	gint64 v = -1;

	if (dur ? !gst_element_query_duration(pipe_, GST_FORMAT_TIME, &v)
		: !gst_element_query_position(pipe_, GST_FORMAT_TIME, &v))
		return -1;
	return v / GST_MSECOND;
}

static gboolean is_playing(void)
{
	GstState st, pend;

	gst_element_get_state(pipe_, &st, &pend, 0);
	return pend == GST_STATE_PLAYING || (pend == GST_STATE_VOID_PENDING && st == GST_STATE_PLAYING);
}

static void seek_to(gint64 ms)
{
	gint64 d = pos_ms(TRUE);

	if (ms < 0)
		ms = 0;
	if (d > 0 && ms > d - 500)
		ms = d - 500;
	ended = FALSE;
	if (!gst_element_seek_simple(pipe_, GST_FORMAT_TIME,
				     GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT |
				     GST_SEEK_FLAG_SNAP_NEAREST, ms * GST_MSECOND))
		fprintf(stderr, "n72-player: seek to %lld ms refused\n", (long long)ms);
}

static void set_playing(gboolean on)
{
	if (on && ended) {
		ended = FALSE;
		seek_to(0);
	}
	gst_element_set_state(pipe_, on ? GST_STATE_PLAYING : GST_STATE_PAUSED);
}

/*
 * The background: the pictures stop at the video decoder's input, by a
 * probe there, in one of two ways.
 *
 * Pictures from a stream of their own (--audio: YouTube): the probe blocks.
 * The stream backs up behind it (decodebin's queue fills, the demuxer
 * waits), so nothing is demuxed, parsed or decoded; only its download goes
 * on into the temporary file, as in front. So the pictures are on the iPod
 * when the player comes back, with or without the network by then.
 * Measured on the device (640x360): the sound alone takes ~19.6% of
 * CPU; dropping pictures instead of blocking took ~31.2% (demuxed and
 * parsed for nothing). The sound's end is then the player's (on_audio_event:
 * the blocked picture sink never sees its stream's end).
 *
 * Pictures and sound from one file (one demuxer): the probe drops the coded
 * buffers. Blocking would stop the demuxer, and the sound with it; dropped,
 * it goes on at the sound's pace. Events pass either way (segments, EOS).
 *
 * The picture sink leaves the pipeline's preroll meanwhile (async off): a
 * seek or a pause from the shade's controls would otherwise wait for a
 * picture that never comes. Back in front, a flushing seek to where the
 * sound is brings a key frame and the pictures resume in time with it
 * (accurate: decoded from the key frame on, shown from that position, no
 * jump in the sound); the probe goes after it, so that nothing from before
 * the seek reaches the screen.
 */
static GstElement *vsink;
static GstElement *vbin;		/* the pictures' own uridecodebin (--audio), else NULL */
static GstElement *vdec;		/* the video decoder (deep-element-added) */
static gulong vdec_probe;
static gboolean has_video;		/* the picture sink has a stream */

static GstPadProbeReturn hold_coded(GstPad *pad, GstPadProbeInfo *info, gpointer ud)
{
	(void)pad;
	(void)info;
	/* (blocking: OK keeps the pad blocked while the probe is there) */
	return GPOINTER_TO_INT(ud) ? GST_PAD_PROBE_OK : GST_PAD_PROBE_DROP;
}

static void bg_set(gboolean on)
{
	GstPad *p;

	if (on == hidden)
		return;
	if (!has_video || !vsink) {
		hidden = on;	/* (sound alone: nothing to hide) */
		return;
	}
	if (on) {
		g_object_set(vsink, "async", FALSE, NULL);
		if (vdec && !vdec_probe && (p = gst_element_get_static_pad(vdec, "sink"))) {
			vdec_probe = gst_pad_add_probe(p, (vbin ? GST_PAD_PROBE_TYPE_BLOCK : 0) |
							  GST_PAD_PROBE_TYPE_BUFFER |
							  GST_PAD_PROBE_TYPE_BUFFER_LIST,
						       hold_coded, GINT_TO_POINTER(vbin != NULL), NULL);
			gst_object_unref(p);
		}
		g_mutex_lock(&show_mx);
		hidden = TRUE;
		drmModeSetPlane(drm, plane_id, crtc_id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
		if (shown)
			gst_sample_unref(shown);	/* (its decoder buffer back) */
		shown = NULL;
		g_mutex_unlock(&show_mx);
		fprintf(stderr, "n72-player: to the background (pictures %s)\n",
			vbin ? "held, their download goes on" : "dropped before the decoder");
		return;
	}
	g_object_set(vsink, "async", TRUE, NULL);
	{
		gint64 at = pos_ms(FALSE);

		if (at >= 0 && !ended &&
		    !gst_element_seek_simple(pipe_, GST_FORMAT_TIME,
					     GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
					     at * GST_MSECOND))
			fprintf(stderr, "n72-player: back in front: seek to %lld ms refused\n",
				(long long)at);
		fprintf(stderr, "n72-player: in front again, pictures from %lld ms\n", (long long)at);
	}
	g_mutex_lock(&show_mx);
	hidden = FALSE;
	g_mutex_unlock(&show_mx);
	if (vdec && vdec_probe && (p = gst_element_get_static_pad(vdec, "sink"))) {
		gst_pad_remove_probe(p, vdec_probe);
		gst_object_unref(p);
	}
	vdec_probe = 0;
}

/*
 * The sound's stream has ended while the pictures are held in the
 * background: their sink will not see an end, so the pipeline would wait
 * for it for good. Once the last of the sound has played out (the sink's
 * 200 ms and the queues before it), the player ends as at any end.
 */
static gboolean bg_ended(gpointer ud)
{
	(void)ud;
	if (hidden && vdec_probe) {
		ended = TRUE;
		g_main_loop_quit(loop);
	}
	return G_SOURCE_REMOVE;
}

static GstPadProbeReturn on_audio_event(GstPad *pad, GstPadProbeInfo *info, gpointer ud)
{
	(void)pad;
	(void)ud;
	if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_EOS && hidden && vbin)
		g_timeout_add(700, bg_ended, NULL);
	return GST_PAD_PROBE_OK;
}

/* The video decoder, as decodebin adds it (inside the uridecodebin). */
static void on_deep_added(GstBin *bin, GstBin *sub, GstElement *el, gpointer ud)
{
	GstElementFactory *f = gst_element_get_factory(el);
	const gchar *k = f ? gst_element_factory_get_metadata(f, GST_ELEMENT_METADATA_KLASS) : NULL;

	(void)bin;
	(void)sub;
	(void)ud;
	if (!vdec && k && strstr(k, "Decoder") && strstr(k, "Video"))
		vdec = gst_object_ref(el);
}

static gboolean on_sock(gint fd, GIOCondition c, gpointer ud)
{
	struct sockaddr_un from;
	socklen_t fl = sizeof(from);
	char buf[256], out[256];
	ssize_t n;

	(void)c;
	(void)ud;
	while ((n = recvfrom(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT,
			     (struct sockaddr *)&from, &fl)) > 0) {
		buf[n] = 0;
		if (!strncmp(buf, "status", 6)) {
			int k = snprintf(out, sizeof(out), "%s %lld %lld %d %d %d\n%s",
					 ended ? "ended" : is_playing() ? "playing" : "paused",
					 (long long)pos_ms(FALSE), (long long)pos_ms(TRUE), rot,
					 hidden ? 1 : 0, has_video ? 1 : 0, title);

			sendto(fd, out, k, MSG_DONTWAIT, (struct sockaddr *)&from, fl);
		} else if (!strcmp(buf, "play")) {
			set_playing(TRUE);
		} else if (!strcmp(buf, "pause")) {
			set_playing(FALSE);
		} else if (!strcmp(buf, "toggle")) {
			set_playing(ended || !is_playing());
		} else if (!strncmp(buf, "seek ", 5)) {
			seek_to(atoll(buf + 5));
		} else if (!strncmp(buf, "skip ", 5)) {
			gint64 p = pos_ms(FALSE);

			if (p >= 0)
				seek_to(p + atoll(buf + 5));
		} else if (!strncmp(buf, "rot ", 4)) {
			int r = atoi(buf + 4);

			if (r == 0 || r == 90 || r == 270) {
				rot = r;
				show(NULL);
			}
		} else if (!strcmp(buf, "bg")) {
			bg_set(TRUE);
		} else if (!strcmp(buf, "fg")) {
			bg_set(FALSE);
		} else if (!strcmp(buf, "quit")) {
			g_main_loop_quit(loop);
		}
		fl = sizeof(from);
	}
	return G_SOURCE_CONTINUE;
}

static bool sock_open(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	socklen_t l = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(SOCK_NAME);

	memcpy(a.sun_path + 1, SOCK_NAME, strlen(SOCK_NAME));
	sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (sock < 0 || bind(sock, (struct sockaddr *)&a, l)) {
		fprintf(stderr, "n72-player: control socket: %s\n", strerror(errno));
		return false;
	}
	g_unix_fd_add(sock, G_IO_IN, on_sock, NULL);
	return true;
}

static void route_read(char *addr, size_t n);
static void route_apply(const char *addr);
static void route_apply_dev(const char *dev, const char *addr);

static gint64 recover_until, recover_first;
/*
 * The Bluetooth device whose output just failed (a speaker gone, its link
 * lost): not gone back to while the route still names it. n72-audio-route
 * leaves its files for a while after the link is gone; going back to it at
 * once failed again, three times in a row, and the third ended the player.
 * Its route file going away, or naming another output, clears it: a device
 * that connects again is used again, paused there as any change of output.
 */
static char route_failed[32];
static char route_addr[32];
static int recover_n;
static gint64 last_pos = -1;		/* the last position known (ms) */

/* twice a second: where the stream is, for a restart after an error */
static gboolean pos_track(gpointer ud)
{
	gint64 p = pos_ms(FALSE);

	(void)ud;
	if (p >= 0 && g_get_monotonic_time() >= recover_until)
		last_pos = p;
	return G_SOURCE_CONTINUE;
}

static gboolean recover_audio(gpointer ud)
{
	(void)ud;
	/* the built-in card cannot go away: there, whatever the route says
	 * (n72-audio-route follows a moment later; route_poll then agrees) */
	route_apply_dev("plug:n72dmix", "");
	gst_element_set_state(pipe_, GST_STATE_PAUSED);
	if (last_pos >= 0)
		seek_to(last_pos);	/* (a flushing seek: the stopped demuxers start again) */
	return G_SOURCE_REMOVE;		/* (paused there: play goes on) */
}

static gboolean on_bus(GstBus *bus, GstMessage *m, gpointer ud)
{
	(void)bus;
	(void)ud;
	switch (GST_MESSAGE_TYPE(m)) {
	case GST_MESSAGE_EOS:
		/* at the end: back where it was started from */
		ended = TRUE;
		g_main_loop_quit(loop);
		break;
	case GST_MESSAGE_ERROR: {
		GError *e = NULL;
		gchar *dbg = NULL;
		/*
		 * The sound output went away under the sink (a Bluetooth
		 * speaker switched off): the error stops the stream, and the
		 * demuxers post their own after it. All of it is one event:
		 * from the first, for a few seconds, errors are not fatal; the
		 * sink is reopened on the built-in output and the stream
		 * restarted where it was (recover_audio, from the main loop).
		 * Three such events in thirty seconds end the player.
		 */
		if ((asink && (GST_MESSAGE_SRC(m) == GST_OBJECT(asink) ||
			       gst_object_has_as_ancestor(GST_MESSAGE_SRC(m), GST_OBJECT(asink)))) ||
		    g_get_monotonic_time() < recover_until) {
			gint64 now = g_get_monotonic_time();

			if (now < recover_until)
				break;		/* (the same event) */
			if (now - recover_first > 30 * G_USEC_PER_SEC) {
				recover_first = now;
				recover_n = 0;
			}
			if (++recover_n <= 3) {
				if (route_addr[0])
					snprintf(route_failed, sizeof(route_failed), "%s", route_addr);
				fprintf(stderr, "n72-player: the sound output failed: to the built-in one\n");
				recover_until = now + 3 * G_USEC_PER_SEC;
				g_idle_add(recover_audio, NULL);
				break;
			}
		}
		gst_message_parse_error(m, &e, &dbg);
		fprintf(stderr, "n72-player: %s (%s)\n", e ? e->message : "error", dbg ? dbg : "");
		g_clear_error(&e);
		g_free(dbg);
		g_main_loop_quit(loop);
		break;
	}
	default:
		break;
	}
	return TRUE;
}

/*
 * Each streaming thread says it has started (stream-status ENTER, posted
 * from the thread itself: the sync handler runs in it). The player runs
 * at nice 5, below the launcher; but sound must not run dry when the
 * launcher is busy (the crackles): the thread feeding ALSA gets a low
 * real-time priority (it does little: ~5 % of the CPU), and the separate
 * sound stream's decoding normal priority. Pictures and the network stay
 * below the launcher.
 */
static GstBusSyncReply on_sync(GstBus *bus, GstMessage *m, gpointer ud)
{
	GstStreamStatusType type;
	GstElement *owner = NULL;

	(void)bus;
	(void)ud;
	if (GST_MESSAGE_TYPE(m) != GST_MESSAGE_STREAM_STATUS)
		return GST_BUS_PASS;
	gst_message_parse_stream_status(m, &type, &owner);
	if (type != GST_STREAM_STATUS_TYPE_ENTER || !owner)
		return GST_BUS_PASS;
	if (owner == asink) {
		struct sched_param sp = { .sched_priority = 5 };

		if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp))
			setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
	} else if (adec && (owner == adec || gst_object_has_as_ancestor(GST_OBJECT(owner),
									  GST_OBJECT(adec)))) {
		setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0);
	}
	return GST_BUS_PASS;
}

/*
 * The sound follows the output as n72-audio-route sets it: a Bluetooth
 * speaker (/run/n72-audio: addr=) or the built-in card. ALSA reads its
 * configuration when a device is opened, so a running player stayed on
 * the output it started with; it now reopens its sink on the new one
 * (paused for that moment).
 */
static char route_addr[32];		/* the Bluetooth device in use, "" built-in */

static void route_read(char *addr, size_t n)
{
	char line[128];
	FILE *f;

	if (!n)
		return;
	addr[0] = 0;
	f = fopen("/run/n72-audio", "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "addr=", 5)) {
			line[strcspn(line, "\r\n")] = 0;
			snprintf(addr, n, "%.*s", (int)(n - 1), line + 5);
		}
	fclose(f);
}

static void route_apply(const char *addr)
{
	char dev[96];

	if (addr[0])
		snprintf(dev, sizeof(dev), "bluealsa:DEV=%s,PROFILE=a2dp", addr);
	else
		snprintf(dev, sizeof(dev), "plug:n72dmix");	/* (not "default": cached) */
	route_apply_dev(dev, addr);
}

static void route_apply_dev(const char *dev, const char *addr)
{
	gboolean playing;

	if (!asink || !GST_OBJECT_PARENT(asink))
		return;
	snprintf(route_addr, sizeof(route_addr), "%s", addr);
	fprintf(stderr, "n72-player: sound to %s\n", dev);
	/* the output changed under the listener (a speaker came or went):
	 * paused there, as a phone does; play goes on on the new one */
	playing = FALSE;
	gst_element_set_state(pipe_, GST_STATE_PAUSED);
	gst_element_set_locked_state(asink, TRUE);
	gst_element_set_state(asink, GST_STATE_NULL);
	g_object_set(asink, "device", dev, NULL);
	gst_element_set_locked_state(asink, FALSE);
	gst_element_sync_state_with_parent(asink);
	if (playing)
		gst_element_set_state(pipe_, GST_STATE_PLAYING);
}

static gboolean route_poll(gpointer ud)
{
	char addr[32];

	(void)ud;
	route_read(addr, sizeof(addr));
	if (route_failed[0] && strcmp(addr, route_failed))
		route_failed[0] = 0;	/* (gone from the route, or another output: usable again) */
	/* (not while a failed output is being replaced: the route file may
	 * still name the speaker that just went away; nor the one that failed,
	 * until it has come again: route_failed) */
	if (strcmp(addr, route_addr) && g_get_monotonic_time() >= recover_until &&
	    (!route_failed[0] || strcmp(addr, route_failed)))
		route_apply(addr);
	return G_SOURCE_CONTINUE;
}

static gboolean route_ev(gint fd, GIOCondition c, gpointer ud)
{
	char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
	gboolean ours = FALSE;
	ssize_t n;

	(void)c;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		char *p = buf;

		while (p < buf + n) {
			struct inotify_event *ev = (struct inotify_event *)p;

			if (ev->len && !strcmp(ev->name, "n72-audio"))
				ours = TRUE;
			p += sizeof(*ev) + ev->len;
		}
	}
	if (ours)
		route_poll(ud);
	return G_SOURCE_CONTINUE;
}

static gboolean on_term(gpointer ud)
{
	(void)ud;
	g_main_loop_quit(loop);
	return G_SOURCE_REMOVE;
}

/* A real URI as it is; a file name made into one. */
static gchar *to_uri(const char *a)
{
	gchar *u;

	if (gst_uri_is_valid(a) && strstr(a, "://"))
		return g_strdup(a);
	u = gst_filename_to_uri(a, NULL);
	return u ? u : g_strdup(a);
}

static GstElement *abin;
static gboolean want_video_audio;	/* sound from the video's URI too */

/*
 * A decoded stream from one of the uridecodebins: pictures to the appsink,
 * sound to the audio branch (from the --audio URI, else the main one).
 */
static void on_pad(GstElement *dec, GstPad *pad, gpointer ud)
{
	gboolean is_audio_src = GPOINTER_TO_INT(ud);
	GstCaps *c = gst_pad_get_current_caps(pad);
	const gchar *name;
	GstPad *sinkpad = NULL;

	(void)dec;
	if (!c)
		c = gst_pad_query_caps(pad, NULL);
	name = gst_structure_get_name(gst_caps_get_structure(c, 0));
	if (g_str_has_prefix(name, "video/") && !is_audio_src)
		sinkpad = gst_element_get_static_pad(vsink, "sink");
	else if (g_str_has_prefix(name, "audio/") && (is_audio_src || want_video_audio))
		sinkpad = gst_element_get_static_pad(abin, "sink");
	if (sinkpad && !gst_pad_is_linked(sinkpad) &&
	    gst_pad_link(pad, sinkpad) != GST_PAD_LINK_OK)
		fprintf(stderr, "n72-player: cannot use %s\n", name);
	if (sinkpad)
		gst_object_unref(sinkpad);
	gst_caps_unref(c);
}

/*
 * audioconvert ! audioresample ! alsasink on n72out (the active output in its
 * own format): a source at another rate is resampled once, here, instead of
 * by ALSA's linear plug.
 */
static GstElement *audio_branch(void)
{
	GstElement *b = gst_bin_new("audio"), *cv, *rs, *sk;
	GstPad *p;

	cv = gst_element_factory_make("audioconvert", NULL);
	rs = gst_element_factory_make("audioresample", NULL);
	/*
	 * The built-in output or a Bluetooth speaker (n72out), with
	 * 200 ms of buffer: the player runs below the launcher (nice 5), and a
	 * launcher animation may hold the CPU for a few frames.
	 */
	sk = gst_element_factory_make("alsasink", NULL);
	if (sk)
		g_object_set(sk, "device", "n72out", "buffer-time", (gint64)200000,
			     "latency-time", (gint64)20000, NULL);
	else
		sk = gst_element_factory_make("autoaudiosink", NULL);
	if (!cv || !rs || !sk)
		return NULL;
	asink = sk;
	gst_bin_add_many(GST_BIN(b), cv, rs, sk, NULL);
	gst_element_link_many(cv, rs, sk, NULL);
	p = gst_element_get_static_pad(cv, "sink");
	gst_pad_add_probe(p, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, on_audio_event, NULL, NULL);
	gst_element_add_pad(b, gst_ghost_pad_new("sink", p));
	gst_object_unref(p);
	return b;
}

static int ndecoders, ndecoders_done;

/* A sink nothing feeds would hold the pipeline back from playing (it
 * waits for its first buffer): once every decoder has all its streams,
 * the unused ones go (no video in a sound file, no sound in a clip). */
static gboolean drop_unused(gpointer ud)
{
	GstElement *sk[2] = { vsink, abin };
	int i;

	(void)ud;
	for (i = 0; i < 2; i++) {
		GstPad *p = gst_element_get_static_pad(sk[i], "sink");
		gboolean linked = gst_pad_is_linked(p);

		gst_object_unref(p);
		if (i == 0)
			has_video = linked;
		if (linked)
			continue;
		gst_element_set_locked_state(sk[i], TRUE);
		gst_element_set_state(sk[i], GST_STATE_NULL);
		gst_bin_remove(GST_BIN(pipe_), sk[i]);	/* (the bin's ref: gone with it) */
		if (i == 0)
			vsink = NULL;
		else
			abin = asink = NULL;	/* (route_apply_dev looks at asink) */
	}
	if (hidden && has_video) {
		/* sent to the background before the streams were known: now
		 * the decoder's input stops too */
		hidden = FALSE;
		bg_set(TRUE);
	}
	return G_SOURCE_REMOVE;
}

static void on_no_more_pads(GstElement *dec, gpointer ud)
{
	(void)dec;
	(void)ud;
	if (++ndecoders_done == ndecoders)
		g_idle_add(drop_unused, NULL);	/* (from the main loop) */
}

/*
 * decodebin has its decoders settle their allocation before their pads
 * are exposed and linked to anything: it asks here (autoplug-query)
 * instead. Answer for the appsink: it takes GstVideoMeta (strides, plane
 * offsets). Without that, the stateless V4L2 decoders copy every picture
 * out of their own (uncached) buffers into system memory (~20 % of the CPU
 * at 640x360, 30 fps) and there is no dma-buf to show without a second
 * copy; with it, their own buffers, dma-bufs, reach the display as they are.
 */
static gboolean on_autoplug_query(GstElement *bin, GstPad *pad, GstElement *el,
				  GstQuery *q, gpointer ud)
{
	GstCaps *c = NULL;

	(void)bin;
	(void)pad;
	(void)el;
	if (GPOINTER_TO_INT(ud) || GST_QUERY_TYPE(q) != GST_QUERY_ALLOCATION)
		return FALSE;
	gst_query_parse_allocation(q, &c, NULL);
	if (!c || gst_caps_is_empty(c) ||
	    !g_str_has_prefix(gst_structure_get_name(gst_caps_get_structure(c, 0)), "video/x-raw"))
		return FALSE;
	if (!gst_query_find_allocation_meta(q, GST_VIDEO_META_API_TYPE, NULL))
		gst_query_add_allocation_meta(q, GST_VIDEO_META_API_TYPE, NULL);
	return TRUE;
}

static GstElement *decoder_for(const char *uri, gboolean is_audio_src)
{
	GstElement *d = gst_element_factory_make("uridecodebin", NULL);

	if (!d)
		return NULL;
	g_object_set(d, "uri", uri, NULL);
	/*
	 * A network stream is downloaded to a temporary file as it plays
	 * (queue2's download buffering; the file is unlinked at once), so
	 * the demuxer reads it at random (pull mode). Streamed (push mode),
	 * qtdemux cannot seek in fragmented MP4 at all (YouTube's DASH
	 * streams: "ignoring seek in push mode"); pulling straight from the
	 * network it scans fragment by fragment, a request each. Seeking back
	 * is now instant, forward as fast as the download gets there.
	 */
	if (g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://"))
		g_object_set(d, "download", TRUE, NULL);
	g_signal_connect(d, "pad-added", G_CALLBACK(on_pad), GINT_TO_POINTER(is_audio_src));
	g_signal_connect(d, "no-more-pads", G_CALLBACK(on_no_more_pads), NULL);
	g_signal_connect(d, "autoplug-query", G_CALLBACK(on_autoplug_query),
			 GINT_TO_POINTER(is_audio_src));
	ndecoders++;
	return d;
}

/* n72-player --ctl CMD: send CMD to the running player; print its answer. */
static int ctl(const char *cmd)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX }, me = { .sun_family = AF_UNIX };
	socklen_t l = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(SOCK_NAME);
	struct timeval tv = { 1, 0 };
	char buf[512];
	ssize_t n;
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	memcpy(a.sun_path + 1, SOCK_NAME, strlen(SOCK_NAME));
	if (fd < 0 || bind(fd, (struct sockaddr *)&me, sizeof(sa_family_t)) ||
	    sendto(fd, cmd, strlen(cmd), 0, (struct sockaddr *)&a, l) < 0) {
		fprintf(stderr, "n72-player: no player running\n");
		return 1;
	}
	if (strncmp(cmd, "status", 6))
		return 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	n = recv(fd, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return 1;
	buf[n] = 0;
	printf("%s\n", buf);
	return 0;
}

static void usage(void)
{
	fprintf(stderr, "usage: n72-player [--audio URI] [--title TITLE] FILE|URI\n"
			"       n72-player --ctl 'status|play|pause|toggle|seek MS|skip MS|rot R|quit'\n");
}

int main(int argc, char **argv)
{
	GstCaps *caps;
	GstAppSinkCallbacks cb = { 0 };
	const char *e = getenv("N72_PLAYER_ROT");
	const char *audio = NULL, *ttl = NULL, *main_arg = NULL;
	gchar *uri;
	int i;

	if (argc == 3 && !strcmp(argv[1], "--ctl"))
		return ctl(argv[2]);
	/* (before GLib looks it up) the downloads on the flash, not in RAM (/tmp: 128 MB in all) */
	if (!access("/var/tmp", W_OK))
		g_setenv("TMPDIR", "/var/tmp", TRUE);

	/* below the launcher: its touch response and animations come first
	 * (decoding is the hardware's; 200 ms of sound is buffered) */
	if (setpriority(PRIO_PROCESS, 0, 5)) {}
	gst_init(&argc, &argv);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--audio") && i + 1 < argc)
			audio = argv[++i];
		else if (!strcmp(argv[i], "--title") && i + 1 < argc)
			ttl = argv[++i];
		else if (argv[i][0] == '-' && argv[i][1] == '-') {
			usage();
			return 2;
		} else
			main_arg = argv[i];
	}
	if (!main_arg) {
		usage();
		return 2;
	}
	if (e && (atoi(e) == 90 || atoi(e) == 270))
		rot = atoi(e);
	if (ttl) {
		snprintf(title, sizeof(title), "%s", ttl);
	} else {
		const char *base = strrchr(main_arg, '/');
		char *dot;

		snprintf(title, sizeof(title), "%s", base ? base + 1 : main_arg);
		dot = strrchr(title, '.');
		if (dot && dot != title)
			*dot = 0;
	}
	if (!drm_open())
		return 1;
	loop = g_main_loop_new(NULL, FALSE);
	sock_open();

	/*
	 * One pipeline, one clock: a uridecodebin for the file or URI (its
	 * pictures, and its sound unless --audio gives another stream) and
	 * one for --audio; seeking and pausing the pipeline moves both.
	 */
	pipe_ = gst_pipeline_new("n72-player");
	vsink = gst_element_factory_make("appsink", NULL);
	abin = audio_branch();
	if (!pipe_ || !vsink || !abin) {
		fprintf(stderr, "n72-player: missing GStreamer elements\n");
		return 1;
	}
	/* (the decoders' DMA_DRM caps carry no usable modifier: plain NV12,
	 * in their own dma-bufs all the same, see on_autoplug_query) */
	caps = gst_caps_from_string("video/x-raw,format=NV12");
	g_object_set(vsink, "caps", caps, "sync", TRUE, "max-buffers", 1,
		     "enable-last-sample", FALSE, "qos", TRUE, NULL);
	gst_caps_unref(caps);
	cb.new_sample = on_sample;
	cb.new_preroll = on_preroll;
	gst_app_sink_set_callbacks(GST_APP_SINK(vsink), &cb, NULL, NULL);
	gst_bin_add_many(GST_BIN(pipe_), vsink, abin, NULL);

	want_video_audio = audio == NULL;
	uri = to_uri(main_arg);
	{
		GstElement *d = decoder_for(uri, FALSE);

		if (!d)
			return 1;
		gst_bin_add(GST_BIN(pipe_), d);
		if (audio)
			vbin = d;	/* (pictures alone: held, not dropped, in the background) */
	}
	g_free(uri);
	if (audio) {
		GstElement *d;

		uri = to_uri(audio);
		d = adec = decoder_for(uri, TRUE);
		g_free(uri);
		if (!d)
			return 1;
		gst_bin_add(GST_BIN(pipe_), d);
	}
	g_signal_connect(pipe_, "deep-element-added", G_CALLBACK(on_deep_added), NULL);
	gst_bus_add_watch(gst_element_get_bus(pipe_), on_bus, NULL);
	gst_bus_set_sync_handler(gst_element_get_bus(pipe_), on_sync, NULL, NULL);
	route_read(route_addr, sizeof(route_addr));	/* (what "default" is now) */
	{
		/* n72-audio-route's file changing (inotify on /run), not a look
		 * every second */
		int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

		if (ino >= 0 && inotify_add_watch(ino, "/run", IN_CREATE | IN_DELETE |
						  IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM) >= 0)
			g_unix_fd_add(ino, G_IO_IN, route_ev, NULL);
		else
			g_timeout_add_seconds(1, route_poll, NULL);
	}
	g_timeout_add(500, pos_track, NULL);
	g_unix_signal_add(SIGTERM, on_term, NULL);
	g_unix_signal_add(SIGINT, on_term, NULL);

	if (gst_element_set_state(pipe_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
		fprintf(stderr, "n72-player: cannot play %s\n", main_arg);
		return 1;
	}
	g_main_loop_run(loop);

	gst_element_set_state(pipe_, GST_STATE_NULL);
	drmModeSetPlane(drm, plane_id, crtc_id, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	g_mutex_lock(&show_mx);
	if (shown)
		gst_sample_unref(shown);
	shown = NULL;
	g_mutex_unlock(&show_mx);
	imports_clear();
	dumb_free(0);
	dumb_free(1);
	gst_object_unref(pipe_);
	return 0;
}
