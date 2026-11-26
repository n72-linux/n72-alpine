// SPDX-License-Identifier: GPL-2.0
/*
 * n72h264: drive the S5L8720's H.264 decoder block from userspace through
 * /dev/mem, to find out how the hardware behaves before the kernel driver
 * is written (register notes: n72-ramboot/video/H264-HW.md).
 *
 *   n72h264 probe                  version, reset behaviour
 *   n72h264 bits FILE.h264         hardware bit reader against a software one
 *   n72h264 dec FILE.h264 OUT [n]  decode n pictures (progressive only), write
 *                                  each as the luma plane then the chroma
 *                                  plane exactly as the hardware stored them
 *   n72h264 v4l2 FILE.h264 OUT [n] the same through the kernel driver
 *                                  (s5l8720-h264, V4L2 stateless, one request
 *                                  per slice); touches no register itself
 *
 * Memory: the 3 MiB above the boot framebuffer (0x0fd00000..0x0fffffff) is
 * outside the kernel's RAM and unused, so it serves as the contiguous
 * memory; /dev/mem maps it uncached.
 *
 * The clock gates are switched here (0x3c50004c bit 21, 0x3c500068 bit 2,
 * 0x3c50006c bit 18; clear = on) and left on.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/media.h>
#include <linux/videodev2.h>
#include <linux/v4l2-controls.h>

typedef uint32_t u32;
typedef int32_t s32;
typedef uint8_t u8;

#define REG_PHYS	0x38f00000
#define REG_SIZE	0x4000
#define CLK_PHYS	0x3c500000
#define MEM_PHYS	0x0fd00000
#define MEM_SIZE	0x00300000

#define M_STREAM	0x000000	/* 256 KiB */
#define M_NMV		0x040000	/* 16 KiB */
#define M_NMB		0x044000	/* 32 KiB */
#define M_PICS		0x050000

static volatile u32 *reg, *clk;
static u8 *mem;
static int verbose;

static u32 rr(u32 o) { return reg[o / 4]; }
static void wr(u32 o, u32 v) { reg[o / 4] = v; }

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void map_all(void)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC);

	if (fd < 0) {
		perror("/dev/mem");
		exit(1);
	}
	reg = mmap(0, REG_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, REG_PHYS);
	clk = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CLK_PHYS);
	mem = mmap(0, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, MEM_PHYS);
	if (reg == MAP_FAILED || clk == MAP_FAILED || mem == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	clk[0x4c / 4] &= ~(1u << 21);
	clk[0x68 / 4] &= ~(1u << 2);
	clk[0x6c / 4] &= ~(1u << 18);
}

/* ---- hardware: resets, NAL feed, bit reader ---- */

static int hw_reset_all(void)
{
	u32 old;
	int i;

	wr(0x1004, (rr(0x1004) & ~0x7ffu) | 0x7ff);
	old = rr(0x1008);
	wr(0x1008, (rr(0x1008) & ~1u) | 1);
	for (i = 0; i < 10001; i++) {
		if (rr(0x1008) == 1) {
			wr(0x1008, (rr(0x1008) & ~1u) | (old & 1));
			return i;
		}
		wr(0x1008, (rr(0x1008) & ~1u) | 1);
	}
	return -1;
}

static int hw_reset_core(void)
{
	int i;

	wr(0x1004, 0x3e0);
	for (i = 0; i < 10001; i++)
		if (!rr(0x1004))
			return i;
	return -1;
}

static void hw_session(void)
{
	wr(0x1204, (MEM_PHYS + M_NMV) >> 10);
	wr(0x1208, (MEM_PHYS + M_NMB) >> 10);
	wr(0x10c4, 1);
	wr(0x1808, 0);
	wr(0x10d0, 0xff);
	wr(0x10d8, 3);
	wr(0x10d8, 1);
	wr(0x10e0, 0);
}

/* Point the block at a NAL (header byte first); returns the header or -1. */
static int hw_nal(u32 phys, u32 len)
{
	u32 off = phys & 0x3ff, v;
	int i;

	wr(0x1004, (rr(0x1004) & ~0xfu) | 0xc);
	for (i = 0; rr(0x1004) & 1; i++)
		if (i > 10000)
			return -1;
	wr(0x1200, (rr(0x1200) & 0xffc00000) | (phys >> 10));
	wr(0x180c, (rr(0x180c) & 0xff800000) | off);
	wr(0x1810, (rr(0x1810) & 0xff800000) | (off + len));
	wr(0x1628, rr(0x1628) & ~0x1ffu);
	wr(0x1814, (rr(0x1814) & 0xc0000000) | 0x20);
	wr(0x1818, (rr(0x1818) & 0xc0000000) | 8);
	wr(0x1804, rr(0x1804) | 1);
	wr(0x1600, (rr(0x1600) & ~0xfffu) | 0x801);
	for (i = 0; i < 10001; i++) {
		v = rr(0x1628);
		if (v & 0x100)
			return v & 0xff;
	}
	return -1;
}

/* A bit reader with two back ends: a buffer of RBSP bytes, or the hardware. */
struct rd {
	int hw;
	const u8 *p;
	u32 nbits, pos;
	u32 count;		/* bits consumed (both back ends) */
};

static u32 rd_u(struct rd *r, int n)
{
	u32 v = 0;

	if (!n)
		return 0;
	r->count += n;
	if (r->hw) {
		v = rr(0x1400 + (n & 31) * 4);
		if (verbose > 1)
			printf("    u(%d) = %x, peek %08x\n", n, v, rr(0x1480));
		return v;
	}
	while (n--) {
		v <<= 1;
		if (r->pos < r->nbits)
			v |= (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
		r->pos++;
	}
	return v;
}

static u32 rd_ue(struct rd *r)
{
	int z = 0;
	u32 v;

	if (r->hw) {
		int i;

		wr(0x1078, 1);
		for (i = 0; !((v = rr(0x107c)) & 0x80); i++)
			if (i > 100000) {
				fprintf(stderr, "ue: no answer (%08x)\n", v);
				exit(1);
			}
		/* the result does not move the reader: skip what it covered */
		if (v & 0x3f)
			rr(0x1400 + (v & 0x1f) * 4);
		if (verbose > 1)
			printf("    ue: 107c=%08x after %d polls, peek %08x\n", v, i, rr(0x1480));
		if (!(v & 0x40)) {
			r->count += v & 0x3f;
			return v >> 8;
		}
		z = v & 0x3f;
		r->count += 2 * z + 1;
		return rr(0x1400 + ((z + 1) & 31) * 4) - 1;
	}
	while (r->pos < r->nbits && !rd_u(r, 1))
		z++;
	if (z > 31)
		return 0;
	return (1u << z) - 1 + rd_u(r, z);
}

static s32 rd_se(struct rd *r)
{
	u32 k;

	if (r->hw) {
		u32 v;
		int z, i;

		wr(0x1078, 3);
		for (i = 0; !((v = rr(0x107c)) & 0x80); i++)
			if (i > 100000) {
				fprintf(stderr, "se: no answer (%08x)\n", v);
				exit(1);
			}
		if (v & 0x3f)
			rr(0x1400 + (v & 0x1f) * 4);
		if (!(v & 0x40)) {
			r->count += v & 0x3f;
			return (s32)v >> 8;
		}
		z = v & 0x3f;
		r->count += 2 * z + 1;
		k = rr(0x1400 + ((z + 1) & 31) * 4) - 1;
	} else {
		k = rd_ue(r);
	}
	return (k & 1) ? (s32)((k >> 1) + 1) : -(s32)(k >> 1);
}

static int rd_more(struct rd *r)
{
	int last;

	if (r->hw)	/* as iOS: no data flag and only the stop bit left */
		return !(!(rr(0x1508) & 0x2000) && rr(0x1480) == 0x80000000);
	if (r->pos >= r->nbits)
		return 0;
	for (last = r->nbits - 1; last >= 0; last--)
		if ((r->p[last >> 3] >> (7 - (last & 7))) & 1)
			break;
	return (int)r->pos < last;
}

/* ---- H.264 syntax ---- */

struct sps {
	int valid, profile_idc, constraint, level_idc, id;
	int chroma_format_idc, matrix;
	u8 sl[8][64];			/* scaling lists, raster order */
	int log2_max_frame_num, poc_type, log2_max_poc_lsb;
	int delta_always_zero, off_non_ref, off_top_bottom, poc_cycle;
	int off_ref_frame[256];
	int max_ref_frames, gaps, width_mbs, height_map_units;
	int frame_mbs_only, mbaff, direct_8x8;
	int crop[4];
};

struct pps {
	int valid, id, sps_id, cabac, bottom_field_poc, slice_groups;
	int ref_default[2], weighted_pred, weighted_bipred;
	int init_qp, init_qs, chroma_qp_off, deblock_ctrl, constrained_intra;
	int redundant_pic_cnt, transform_8x8, matrix, chroma_qp_off2;
	int any_matrix;			/* lists other than flat ones apply */
	u8 sl[8][64];
};

struct slice {
	int nal_type, nal_ref_idc;
	int first_mb, type, pps_id, frame_num, field_pic, bottom_field;
	int idr_pic_id, poc_lsb, delta_poc_bottom, delta_poc[2];
	int redundant_pic_cnt, direct_spatial, override, num_ref[2];
	int nmod[2];
	struct { int idc; u32 val; } mod[2][66];
	int luma_denom, chroma_denom;
	int lflag[2][32], cflag[2][32];
	int lw[2][32], lo[2][32], cw[2][32][2], co[2][32][2];
	int no_output_of_prior, long_term_ref, adaptive, nmmco;
	struct { int op; u32 a, b; } mmco[66];
	int cabac_init_idc, qp_delta, sp_for_switch, qs_delta;
	int disable_deblock, alpha_div2, beta_div2;
	u32 header_bits;
};

static struct sps spss[32];
static struct pps ppss[256];

static const u8 zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const u8 zz8[64] = {
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
/* the standard's default lists, in zig-zag order as it prints them */
static const u8 def4[2][16] = {
	{ 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 },
	{ 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 } };
static const u8 def8[2][64] = {
	{ 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	  23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	  27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	  31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 },
	{ 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	  21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	  24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	  27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 } };

static void default_list(u8 *out, int i)
{
	int j;

	if (i < 6)
		for (j = 0; j < 16; j++)
			out[zz4[j]] = def4[i >= 3][j];
	else
		for (j = 0; j < 64; j++)
			out[zz8[j]] = def8[i & 1][j];
}

/*
 * The eight lists of an SPS or PPS (4:2:0), into raster order. fb is what
 * list 0, 3, 6 and 7 fall back to when absent (NULL: the default lists).
 */
static void parse_scaling_lists(struct rd *r, u8 sl[8][64], int n, u8 fb[8][64])
{
	int i, j;

	for (i = 0; i < 8; i++) {
		int size = i < 6 ? 16 : 64, last = 8, next = 8, use_default = 0;

		if (i < n && rd_u(r, 1)) {
			for (j = 0; j < size; j++) {
				if (next) {
					next = (last + rd_se(r) + 256) % 256;
					if (!j && !next)
						use_default = 1;
				}
				last = next ? next : last;
				sl[i][i < 6 ? zz4[j] : zz8[j]] = last;
			}
			if (use_default)
				default_list(sl[i], i);
		} else if (i == 0 || i == 3 || i >= 6) {
			if (fb)
				memcpy(sl[i], fb[i], 64);
			else
				default_list(sl[i], i);
		} else {
			memcpy(sl[i], sl[i - 1], 64);
		}
	}
}

static int parse_sps(struct rd *r, struct sps *s)
{
	int i;

	memset(s, 0, sizeof(*s));
	s->profile_idc = rd_u(r, 8);
	s->constraint = rd_u(r, 8);
	s->level_idc = rd_u(r, 8);
	s->id = rd_ue(r);
	s->chroma_format_idc = 1;
	if (s->profile_idc == 100 || s->profile_idc == 110 ||
	    s->profile_idc == 122 || s->profile_idc == 244 ||
	    s->profile_idc == 44 || s->profile_idc == 83 ||
	    s->profile_idc == 86 || s->profile_idc == 118 ||
	    s->profile_idc == 128) {
		s->chroma_format_idc = rd_ue(r);
		if (s->chroma_format_idc == 3)
			rd_u(r, 1);
		rd_ue(r);
		rd_ue(r);
		rd_u(r, 1);
		s->matrix = rd_u(r, 1);
		if (s->matrix)
			parse_scaling_lists(r, s->sl, 8, NULL);
	}
	if (!s->matrix)
		memset(s->sl, 16, sizeof(s->sl));
	s->log2_max_frame_num = rd_ue(r) + 4;
	s->poc_type = rd_ue(r);
	if (s->poc_type == 0) {
		s->log2_max_poc_lsb = rd_ue(r) + 4;
	} else if (s->poc_type == 1) {
		s->delta_always_zero = rd_u(r, 1);
		s->off_non_ref = rd_se(r);
		s->off_top_bottom = rd_se(r);
		s->poc_cycle = rd_ue(r) & 0xff;
		for (i = 0; i < s->poc_cycle; i++)
			s->off_ref_frame[i] = rd_se(r);
	}
	s->max_ref_frames = rd_ue(r);
	s->gaps = rd_u(r, 1);
	s->width_mbs = rd_ue(r) + 1;
	s->height_map_units = rd_ue(r) + 1;
	s->frame_mbs_only = rd_u(r, 1);
	if (!s->frame_mbs_only)
		s->mbaff = rd_u(r, 1);
	s->direct_8x8 = rd_u(r, 1);
	if (rd_u(r, 1))
		for (i = 0; i < 4; i++)
			s->crop[i] = rd_ue(r);
	s->valid = 1;
	return s->id < 32 ? 0 : -1;
}

static int parse_pps(struct rd *r, struct pps *p)
{
	memset(p, 0, sizeof(*p));
	p->id = rd_ue(r);
	p->sps_id = rd_ue(r);
	p->cabac = rd_u(r, 1);
	p->bottom_field_poc = rd_u(r, 1);
	p->slice_groups = rd_ue(r);
	if (p->slice_groups)
		return -1;
	p->ref_default[0] = rd_ue(r) + 1;
	p->ref_default[1] = rd_ue(r) + 1;
	p->weighted_pred = rd_u(r, 1);
	p->weighted_bipred = rd_u(r, 2);
	p->init_qp = rd_se(r);
	p->init_qs = rd_se(r);
	p->chroma_qp_off = rd_se(r);
	p->deblock_ctrl = rd_u(r, 1);
	p->constrained_intra = rd_u(r, 1);
	p->redundant_pic_cnt = rd_u(r, 1);
	p->chroma_qp_off2 = p->chroma_qp_off;
	if (p->sps_id < 32) {
		memcpy(p->sl, spss[p->sps_id].sl, sizeof(p->sl));
		p->any_matrix = spss[p->sps_id].matrix;
	}
	if (rd_more(r)) {
		p->transform_8x8 = rd_u(r, 1);
		p->matrix = rd_u(r, 1);
		if (p->matrix) {
			u8 fb[8][64];

			memcpy(fb, p->sl, sizeof(fb));
			parse_scaling_lists(r, p->sl, 6 + 2 * p->transform_8x8,
					    p->any_matrix ? fb : NULL);
			p->any_matrix = 1;
		}
		p->chroma_qp_off2 = rd_se(r);
	}
	p->valid = 1;
	return (p->id < 256 && p->sps_id < 32) ? 0 : -1;
}

enum { SL_P, SL_B, SL_I, SL_SP, SL_SI };

static int parse_slice(struct rd *r, struct slice *h, int nal_type, int ref_idc)
{
	const struct pps *p;
	const struct sps *s;
	int i, l, c;

	memset(h, 0, sizeof(*h));
	h->nal_type = nal_type;
	h->nal_ref_idc = ref_idc;
	h->first_mb = rd_ue(r);
	h->type = rd_ue(r) % 5;
	h->pps_id = rd_ue(r);
	if (h->pps_id > 255 || !ppss[h->pps_id].valid)
		return -1;
	p = &ppss[h->pps_id];
	s = &spss[p->sps_id];
	if (!s->valid)
		return -1;
	h->frame_num = rd_u(r, s->log2_max_frame_num);
	if (!s->frame_mbs_only) {
		h->field_pic = rd_u(r, 1);
		if (h->field_pic)
			h->bottom_field = rd_u(r, 1);
	}
	if (nal_type == 5)
		h->idr_pic_id = rd_ue(r);
	if (s->poc_type == 0) {
		h->poc_lsb = rd_u(r, s->log2_max_poc_lsb);
		if (p->bottom_field_poc && !h->field_pic)
			h->delta_poc_bottom = rd_se(r);
	} else if (s->poc_type == 1 && !s->delta_always_zero) {
		h->delta_poc[0] = rd_se(r);
		if (p->bottom_field_poc && !h->field_pic)
			h->delta_poc[1] = rd_se(r);
	}
	if (p->redundant_pic_cnt)
		h->redundant_pic_cnt = rd_ue(r);
	if (h->type == SL_B)
		h->direct_spatial = rd_u(r, 1);
	h->num_ref[0] = p->ref_default[0];
	h->num_ref[1] = p->ref_default[1];
	if (h->type == SL_P || h->type == SL_SP || h->type == SL_B) {
		h->override = rd_u(r, 1);
		if (h->override) {
			h->num_ref[0] = rd_ue(r) + 1;
			if (h->type == SL_B)
				h->num_ref[1] = rd_ue(r) + 1;
		}
	}
	if (h->num_ref[0] > 32 || h->num_ref[1] > 32)
		return -1;
	if (h->type != SL_I && h->type != SL_SI) {
		for (l = 0; l < (h->type == SL_B ? 2 : 1); l++) {
			if (!rd_u(r, 1))
				continue;
			for (i = 0; i < 66; i++) {
				h->mod[l][i].idc = rd_ue(r);
				if (h->mod[l][i].idc == 3)
					break;
				h->mod[l][i].val = rd_ue(r);
			}
			h->nmod[l] = i;
		}
	}
	if ((p->weighted_pred && (h->type == SL_P || h->type == SL_SP)) ||
	    (p->weighted_bipred == 1 && h->type == SL_B)) {
		h->luma_denom = rd_ue(r);
		if (s->chroma_format_idc)
			h->chroma_denom = rd_ue(r);
		for (l = 0; l < (h->type == SL_B ? 2 : 1); l++) {
			for (i = 0; i < h->num_ref[l]; i++) {
				h->lw[l][i] = 1 << h->luma_denom;
				h->lflag[l][i] = rd_u(r, 1);
				if (h->lflag[l][i]) {
					h->lw[l][i] = rd_se(r);
					h->lo[l][i] = rd_se(r);
				}
				h->cw[l][i][0] = h->cw[l][i][1] = 1 << h->chroma_denom;
				if (!s->chroma_format_idc)
					continue;
				h->cflag[l][i] = rd_u(r, 1);
				if (h->cflag[l][i])
					for (c = 0; c < 2; c++) {
						h->cw[l][i][c] = rd_se(r);
						h->co[l][i][c] = rd_se(r);
					}
			}
		}
	}
	if (ref_idc) {
		if (nal_type == 5) {
			h->no_output_of_prior = rd_u(r, 1);
			h->long_term_ref = rd_u(r, 1);
		} else {
			h->adaptive = rd_u(r, 1);
			if (h->adaptive) {
				for (i = 0; i < 66; i++) {
					int op = rd_ue(r);

					h->mmco[i].op = op;
					if (!op)
						break;
					if (op == 1 || op == 3)
						h->mmco[i].a = rd_ue(r);
					if (op == 2)
						h->mmco[i].a = rd_ue(r);
					if (op == 3 || op == 6)
						h->mmco[i].b = rd_ue(r);
					if (op == 4)
						h->mmco[i].a = rd_ue(r);
				}
				h->nmmco = i;
			}
		}
	}
	if (p->cabac && h->type != SL_I && h->type != SL_SI)
		h->cabac_init_idc = rd_ue(r);
	h->qp_delta = rd_se(r);
	if (h->type == SL_SP || h->type == SL_SI) {
		if (h->type == SL_SP)
			h->sp_for_switch = rd_u(r, 1);
		h->qs_delta = rd_se(r);
	}
	if (p->deblock_ctrl) {
		h->disable_deblock = rd_ue(r);
		if (h->disable_deblock != 1) {
			h->alpha_div2 = rd_se(r);
			h->beta_div2 = rd_se(r);
		}
	}
	h->header_bits = r->count;
	return 0;
}

/* ---- Annex B ---- */

struct nal { const u8 *p; u32 len; };

static int split_nals(const u8 *d, u32 n, struct nal *out, int max)
{
	u32 i = 0, start = 0;
	int cnt = 0, have = 0;

	while (i + 3 <= n) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
			if (have && cnt < max) {
				u32 e = i;

				while (e > start && d[e - 1] == 0)
					e--;
				out[cnt].p = d + start;
				out[cnt++].len = e - start;
			}
			start = i + 3;
			have = 1;
			i += 3;
		} else {
			i++;
		}
	}
	if (have && cnt < max) {
		u32 e = n;

		while (e > start && d[e - 1] == 0)
			e--;
		out[cnt].p = d + start;
		out[cnt++].len = e - start;
	}
	return cnt;
}

/* NAL payload (after the header byte) without emulation prevention bytes. */
static u32 to_rbsp(const u8 *p, u32 len, u8 *out)
{
	u32 i, n = 0, z = 0;

	for (i = 1; i < len; i++) {
		if (z >= 2 && p[i] == 3) {
			z = 0;
			continue;
		}
		z = p[i] ? 0 : z + 1;
		out[n++] = p[i];
	}
	return n;
}

static u32 put_nal(const struct nal *n, u32 off)
{
	memcpy(mem + M_STREAM + off, n->p, n->len);
	memset(mem + M_STREAM + off + n->len, 0, 64);
	return MEM_PHYS + M_STREAM + off;
}

/* ---- decoding ---- */

struct pic {
	int used, slot, ref;		/* ref: 0 no, 1 short, 2 long */
	int frame_num, frame_num_wrap, long_idx;
	int top_poc, bot_poc, poc;
	unsigned long ts;		/* V4L2: the picture's buffer timestamp, us */
};

#define NPIC 18
static struct pic dpb[NPIC];
static struct pic *cur;
static int slot_used[20], nslots;
static u32 pic_w, pic_h, luma_sz, slot_sz;

/* every buffer starts on a 1 KiB boundary: the hardware takes address >> 10 */
#define K1(x) (((x) + 0x3ff) & ~0x3ffu)
static u32 slot_luma(int k) { return M_PICS + k * slot_sz; }
static u32 slot_chroma(int k) { return slot_luma(k) + K1(luma_sz) + 0x400; }
static u32 slot_mv(int k) { return slot_chroma(k) + K1(luma_sz / 2) + 0x400; }

static int clip3(int lo, int hi, int v) { return v < lo ? lo : v > hi ? hi : v; }

static int dist_scale(int cur_poc, int poc0, int poc1, int longterm)
{
	int tb = clip3(-128, 127, cur_poc - poc0);
	int td = clip3(-128, 127, poc1 - poc0);
	int tx;

	if (longterm || !td)
		return 0x400;
	tx = (16384 + abs(td / 2)) / td;
	return clip3(-1024, 1023, (tb * tx + 32) >> 6);
}

static void build_lists(const struct sps *s, const struct slice *h,
			struct pic *list[2][33], int n[2])
{
	struct pic *sh[NPIC], *lg[NPIC], *t;
	int nsh = 0, nlg = 0, i, j, l, max_fn = 1 << s->log2_max_frame_num;

	n[0] = n[1] = 0;
	for (i = 0; i < NPIC; i++) {
		struct pic *p = &dpb[i];

		if (!p->used || p == cur || !p->ref)
			continue;
		if (p->ref == 1) {
			p->frame_num_wrap = p->frame_num > h->frame_num ?
					    p->frame_num - max_fn : p->frame_num;
			sh[nsh++] = p;
		} else {
			lg[nlg++] = p;
		}
	}
	for (i = 0; i < nlg; i++)
		for (j = i + 1; j < nlg; j++)
			if (lg[j]->long_idx < lg[i]->long_idx) {
				t = lg[i]; lg[i] = lg[j]; lg[j] = t;
			}
	if (h->type != SL_B) {
		for (i = 0; i < nsh; i++)
			for (j = i + 1; j < nsh; j++)
				if (sh[j]->frame_num_wrap > sh[i]->frame_num_wrap) {
					t = sh[i]; sh[i] = sh[j]; sh[j] = t;
				}
		for (i = 0; i < nsh; i++)
			list[0][n[0]++] = sh[i];
	} else {
		for (i = 0; i < nsh; i++)
			for (j = i + 1; j < nsh; j++)
				if (sh[j]->poc > sh[i]->poc) {
					t = sh[i]; sh[i] = sh[j]; sh[j] = t;
				}
		/* sh is in descending POC order */
		for (i = 0; i < nsh; i++)
			if (sh[i]->poc < cur->poc)
				list[0][n[0]++] = sh[i];
		for (i = nsh - 1; i >= 0; i--)
			if (sh[i]->poc > cur->poc)
				list[0][n[0]++] = sh[i];
		for (i = nsh - 1; i >= 0; i--)
			if (sh[i]->poc > cur->poc)
				list[1][n[1]++] = sh[i];
		for (i = 0; i < nsh; i++)
			if (sh[i]->poc < cur->poc)
				list[1][n[1]++] = sh[i];
	}
	for (i = 0; i < nlg; i++) {
		list[0][n[0]++] = lg[i];
		if (h->type == SL_B)
			list[1][n[1]++] = lg[i];
	}
	if (h->type == SL_B && n[1] > 1 && n[0] == n[1] &&
	    !memcmp(list[0], list[1], n[0] * sizeof(list[0][0]))) {
		t = list[1][0]; list[1][0] = list[1][1]; list[1][1] = t;
	}
	for (l = 0; l < 2; l++) {
		int want = (l == 0 || h->type == SL_B) ? h->num_ref[l] : 0;
		int pred = h->frame_num, idx = 0, m;

		for (i = n[l]; i < want; i++)
			list[l][i] = n[l] ? list[l][0] : NULL;
		n[l] = want;
		for (m = 0; m < h->nmod[l] && idx < want; m++) {
			struct pic *f = NULL;
			int k;

			if (h->mod[l][m].idc < 2) {
				int d = h->mod[l][m].val + 1, num;

				if (h->mod[l][m].idc == 0) {
					pred -= d;
					if (pred < 0)
						pred += max_fn;
				} else {
					pred += d;
					if (pred >= max_fn)
						pred -= max_fn;
				}
				num = pred > h->frame_num ? pred - max_fn : pred;
				for (i = 0; i < nsh; i++)
					if (sh[i]->frame_num_wrap == num)
						f = sh[i];
			} else {
				for (i = 0; i < nlg; i++)
					if (lg[i]->long_idx == (int)h->mod[l][m].val)
						f = lg[i];
			}
			if (!f) {
				fprintf(stderr, "list modification: picture not found\n");
				continue;
			}
			for (k = want; k > idx; k--)
				list[l][k] = list[l][k - 1];
			list[l][idx++] = f;
			for (k = j = idx; k <= want; k++)
				if (list[l][k] != f)
					list[l][j++] = list[l][k];
		}
	}
}

static void unref(struct pic *p)
{
	p->ref = 0;
	if (p != cur) {
		p->used = 0;
		slot_used[p->slot] = 0;
	}
}

static void mark_picture(const struct sps *s, const struct slice *h)
{
	int i, m, nref = 0, max_fn = 1 << s->log2_max_frame_num;
	struct pic *old = NULL;

	if (!h->nal_ref_idc)
		return;
	if (h->nal_type == 5) {
		cur->ref = h->long_term_ref ? 2 : 1;
		cur->long_idx = 0;
		return;
	}
	for (i = 0; i < NPIC; i++)
		if (dpb[i].used && dpb[i].ref == 1 && &dpb[i] != cur)
			dpb[i].frame_num_wrap = dpb[i].frame_num > h->frame_num ?
				dpb[i].frame_num - max_fn : dpb[i].frame_num;
	cur->ref = 1;
	if (h->adaptive) {
		for (m = 0; m < h->nmmco; m++) {
			int op = h->mmco[m].op;
			int num = h->frame_num - ((int)h->mmco[m].a + 1);

			for (i = 0; i < NPIC; i++) {
				struct pic *p = &dpb[i];

				if (!p->used || p == cur)
					continue;
				if (op == 1 && p->ref == 1 && p->frame_num_wrap == num)
					unref(p);
				else if (op == 2 && p->ref == 2 &&
					 p->long_idx == (int)h->mmco[m].a)
					unref(p);
				else if (op == 3 && p->ref == 2 &&
					 p->long_idx == (int)h->mmco[m].b)
					unref(p);
				else if (op == 4 && p->ref == 2 &&
					 p->long_idx >= (int)h->mmco[m].a)
					unref(p);
				else if (op == 5 && p->ref)
					unref(p);
				else if (op == 6 && p->ref == 2 &&
					 p->long_idx == (int)h->mmco[m].b)
					unref(p);
			}
			if (op == 3)
				for (i = 0; i < NPIC; i++)
					if (dpb[i].used && dpb[i].ref == 1 &&
					    &dpb[i] != cur &&
					    dpb[i].frame_num_wrap == num) {
						dpb[i].ref = 2;
						dpb[i].long_idx = h->mmco[m].b;
					}
			if (op == 5) {
				int t = cur->poc;

				cur->frame_num = 0;
				cur->top_poc -= t;
				cur->bot_poc -= t;
				cur->poc = 0;
			}
			if (op == 6) {
				cur->ref = 2;
				cur->long_idx = h->mmco[m].b;
			}
		}
		return;
	}
	for (i = 0; i < NPIC; i++) {
		struct pic *p = &dpb[i];

		if (!p->used || p == cur || !p->ref)
			continue;
		nref++;
		if (p->ref == 1 && (!old || p->frame_num_wrap < old->frame_num_wrap))
			old = p;
	}
	if (nref >= (s->max_ref_frames ? s->max_ref_frames : 1) && old)
		unref(old);
}

struct poc_state {
	int prev_msb, prev_lsb, prev_fn, prev_fn_off, had_mmco5;
};

static void calc_poc(const struct sps *s, const struct slice *h,
		     struct poc_state *st, struct pic *p)
{
	int max_fn = 1 << s->log2_max_frame_num, idr = h->nal_type == 5;
	int fn_off, i;

	if (s->poc_type == 0) {
		int max_lsb = 1 << s->log2_max_poc_lsb, msb;

		if (idr || st->had_mmco5)
			st->prev_msb = st->prev_lsb = 0;
		if (h->poc_lsb < st->prev_lsb &&
		    st->prev_lsb - h->poc_lsb >= max_lsb / 2)
			msb = st->prev_msb + max_lsb;
		else if (h->poc_lsb > st->prev_lsb &&
			 h->poc_lsb - st->prev_lsb > max_lsb / 2)
			msb = st->prev_msb - max_lsb;
		else
			msb = st->prev_msb;
		p->top_poc = msb + h->poc_lsb;
		p->bot_poc = p->top_poc + h->delta_poc_bottom;
		if (h->nal_ref_idc) {
			st->prev_msb = msb;
			st->prev_lsb = h->poc_lsb;
		}
	} else {
		if (idr)
			fn_off = 0;
		else if (st->prev_fn > h->frame_num)
			fn_off = st->prev_fn_off + max_fn;
		else
			fn_off = st->prev_fn_off;
		if (st->had_mmco5)
			fn_off = 0;
		if (s->poc_type == 2) {
			p->top_poc = idr ? 0 : 2 * (fn_off + h->frame_num) -
						!h->nal_ref_idc;
			p->bot_poc = p->top_poc;
		} else {
			int abs_fn = s->poc_cycle ? fn_off + h->frame_num : 0;
			int exp = 0, per_cycle = 0;

			if (!h->nal_ref_idc && abs_fn > 0)
				abs_fn--;
			for (i = 0; i < s->poc_cycle; i++)
				per_cycle += s->off_ref_frame[i];
			if (abs_fn > 0) {
				exp = ((abs_fn - 1) / s->poc_cycle) * per_cycle;
				for (i = 0; i <= (abs_fn - 1) % s->poc_cycle; i++)
					exp += s->off_ref_frame[i];
			}
			if (!h->nal_ref_idc)
				exp += s->off_non_ref;
			p->top_poc = exp + h->delta_poc[0];
			p->bot_poc = p->top_poc + s->off_top_bottom + h->delta_poc[1];
		}
		st->prev_fn_off = fn_off;
	}
	st->prev_fn = h->frame_num;
	st->had_mmco5 = 0;
	p->poc = p->top_poc < p->bot_poc ? p->top_poc : p->bot_poc;
}

/* Options for experiments. */
static int opt_walk;		/* reach slice_data by parsing with the hardware */
static int opt_no_d8_pulse;
static int opt_annexb;		/* V4L2: buffers with a start code */
static int opt_show;		/* V4L2: scale each picture onto the screen */
static int opt_fps;		/* with -show: pictures per second, 0 = flat out */
static int opt_delay;		/* bit mask: where to wait 300 us */
static int opt_us = 300, opt_again;
static void busy(void)
{
	double t = now_ms() + opt_us / 1e3;

	while (now_ms() < t)
		;
}
#define DELAY(b) do { if (opt_delay & (b)) busy(); } while (0)
static int opt_mark = -1;	/* fill pictures with this byte before decoding */

static void program_slice(const struct sps *s, const struct pps *p,
			  const struct slice *h, int first,
			  struct pic *list[2][33], int n[2])
{
	int k = cur->slot, i, l, c;
	u32 v;

	if (first) {
		wr(0x120c + 4 * k, (MEM_PHYS + slot_luma(k)) >> 10);
		wr(0x125c + 4 * k, (MEM_PHYS + slot_chroma(k)) >> 10);
		wr(0x12ac + 4 * k, (MEM_PHYS + slot_mv(k)) >> 10);
		if (s->profile_idc >= 100) {
			for (i = 0; i < 6 * 16; i++)
				wr(0x2a00 + 0x40 * (i / 16) + 4 * (i % 16),
				   p->sl[i / 16][i % 16]);
			for (i = 0; i < 64; i++) {
				wr(0x2800 + 4 * i, p->sl[6][i]);
				wr(0x2900 + 4 * i, p->sl[7][i]);
			}
		}
		wr(0x1038, 0);
		wr(0x103c, 0);
	} else {
		wr(0x1038, h->first_mb / s->width_mbs);
		wr(0x103c, h->first_mb % s->width_mbs);
	}

	if ((p->weighted_pred && (h->type == SL_P || h->type == SL_SP)) ||
	    (p->weighted_bipred == 1 && h->type == SL_B)) {
		for (l = 0; l < (h->type == SL_B ? 2 : 1); l++)
			for (i = 0; i < n[l]; i++) {
				int w = 64 * l + i;

				wr(0x400 + 4 * w, (h->lw[l][i] & 0xff) |
				   (h->lo[l][i] & 0xff) << 8);
				wr(0x400 + 4 * (w + 32),
				   (h->cw[l][i][0] & 0xff) |
				   (h->co[l][i][0] & 0xff) << 8 |
				   (h->cw[l][i][1] & 0xff) << 16 |
				   (u32)(h->co[l][i][1] & 0xff) << 24);
				if (h->type != SL_B)
					continue;
				wr(0x3400 + 4 * w, h->lw[l][i] == 128);
				wr(0x3400 + 4 * (w + 32),
				   (h->cw[l][i][0] == 128) |
				   (h->cw[l][i][1] == 128) << 1);
			}
	} else if (p->weighted_bipred == 2 && h->type == SL_B) {
		for (l = 0; l < n[1]; l++)
			for (i = 0; i < n[0]; i += 4) {
				u32 w = 0, f = 0;

				for (c = 0; c < 4 && i + c < n[0]; c++) {
					struct pic *r0 = list[0][i + c], *r1 = list[1][l];
					int d, w0 = 32;

					if (r0 && r1 && r0->ref == 1 && r1->ref == 1 &&
					    r1->poc != r0->poc) {
						d = dist_scale(cur->poc, r0->poc, r1->poc, 0) >> 2;
						if (d >= -64 && d <= 128)
							w0 = 64 - d;
					}
					w |= (u32)(w0 & 0xff) << (8 * c);
					f |= (w0 == 128) << c;
				}
				wr(0x400 + 4 * (l * 8 + i / 4), w);
				wr(0x3400 + 4 * (l * 8 + i / 4), f);
			}
	}

	wr(0x10cc, h->cabac_init_idc);

	if (h->type != SL_I && h->type != SL_SI) {
		for (l = 0; l < 2; l++)
			for (i = 0; i < 32; i++) {
				struct pic *r = i < n[l] ? list[l][i] : NULL;

				v = r ? (3 + r->slot) | (23 + r->slot) << 8 : 0;
				wr(0x100 + 0x80 * l + 4 * i, v);
			}
		for (i = n[0] - 1; i >= 0; i--)
			if (list[0][i])
				wr(4 * ((3 + list[0][i]->slot) & 0x1f), i);
		v = rr(0x1048) & ~0x3fu;
		if (h->type == SL_B && n[1] && list[1][0]) {
			struct pic *col = list[1][0];

			for (i = 0; i < n[0]; i++) {
				struct pic *r0 = list[0][i];

				wr(0x200 + 4 * i, r0 ? dist_scale(cur->poc, r0->poc,
				   col->poc, r0->ref == 2) & 0xfff : 0x400);
			}
			v |= 1;
			if (abs(col->bot_poc - cur->poc) <= abs(col->top_poc - cur->poc))
				v |= 4;
			if (col->ref != 2)
				v |= 8;
			v |= s->direct_8x8 << 4 | s->frame_mbs_only << 5;
		}
		wr(0x1048, v);
	}

	wr(0x1008, h->field_pic);
	wr(0x100c, !h->bottom_field);
	wr(0x1010, h->direct_spatial);
	wr(0x1014, s->mbaff && !h->field_pic);
	wr(0x1018, p->constrained_intra);
	wr(0x101c, h->nal_ref_idc != 0);
	wr(0x1020, p->cabac);
	wr(0x1024, (p->chroma_qp_off & 0x1f) | (p->chroma_qp_off2 & 0x1f) << 5);
	wr(0x1028, 26 + p->init_qp + h->qp_delta);
	wr(0x102c, h->type);
	wr(0x1030, s->width_mbs);
	wr(0x1034, s->height_map_units * (2 - s->frame_mbs_only) >> h->field_pic);
	wr(0x1040, h->num_ref[0] - 1);
	wr(0x1044, h->type == SL_B ? h->num_ref[1] - 1 : -1);
	wr(0x104c, p->weighted_pred);
	wr(0x1050, p->weighted_bipred);
	if (p->weighted_bipred == 2 && h->type == SL_B) {
		wr(0x1054, 5);
		wr(0x1058, 5);
	} else {
		wr(0x1054, h->luma_denom);
		wr(0x1058, h->chroma_denom);
	}
	wr(0x105c, h->disable_deblock);
	wr(0x1060, h->alpha_div2 * 2);
	wr(0x1064, h->beta_div2 * 2);
	v = 43 + k;
	if (h->type == SL_B && n[1] && list[1][0])
		v |= (43 + list[1][0]->slot) << 8;
	wr(0x1068, v | 1 << 16 | 2 << 24);
	wr(0x106c, (3 + k) | (23 + k) << 8);
	wr(0x10d4, (s->profile_idc == 100) | s->chroma_format_idc << 1 |
	   p->transform_8x8 << 3);
}

/* Returns the status register, or 0 on a time-out. */
static u32 run_slice(double *ms)
{
	double t0 = now_ms(), t;
	u32 st, prev = ~0u;

	wr(0x1078, 0);
	wr(0x1000, 1);
	do {
		st = rr(0x1074);
		t = now_ms();
		if (verbose > 1 && st != prev) {
			printf("    %.2f ms: status %08x pos %08x\n", t - t0, st, rr(0x1070));
			prev = st;
		}
	} while (!(st & 0xff) && t - t0 < 500);
	*ms = t - t0;
	wr(0x1074, st);
	wr(0x10c0, 0);
	wr(0x1508, 0);
	if (!opt_no_d8_pulse) {
		wr(0x10d8, (rr(0x10d8) & ~3u) | 3);
		wr(0x10d8, (rr(0x10d8) & ~3u) | 1);
	}
	return st;
}

static u8 *load(const char *path, u32 *len)
{
	FILE *f = fopen(path, "rb");
	u8 *d;

	if (!f) {
		perror(path);
		exit(1);
	}
	fseek(f, 0, SEEK_END);
	*len = ftell(f);
	fseek(f, 0, SEEK_SET);
	d = malloc(*len + 16);
	if (fread(d, 1, *len, f) != *len)
		exit(1);
	fclose(f);
	return d;
}


/* ---- the same decode through the kernel driver ---- */

#define NCAP 20
static int use_v4l2, vfd = -1, mfd = -1, req_fd = -1;
static struct v4l2_pix_format cap_fmt;
static u8 *out_map;
static struct { u8 *map; int out; unsigned long ts; } cap[NCAP];
static int ncap, cap_errors, cap_written;
static unsigned long ts_counter;
static FILE *v4l2_fo;

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

#define DIE(what) do { perror(what); exit(1); } while (0)

static void v4l2_open(void)
{
	char path[32];
	int i;

	for (i = 0; i < 8 && vfd < 0; i++) {
		struct v4l2_capability c;

		snprintf(path, sizeof(path), "/dev/video%d", i);
		vfd = open(path, O_RDWR | O_NONBLOCK);
		if (vfd < 0)
			continue;
		if (xioctl(vfd, VIDIOC_QUERYCAP, &c) || strcmp((char *)c.driver, "s5l8720-h264")) {
			close(vfd);
			vfd = -1;
		}
	}
	for (i = 0; i < 8 && mfd < 0; i++) {
		struct media_device_info m;

		snprintf(path, sizeof(path), "/dev/media%d", i);
		mfd = open(path, O_RDWR);
		if (mfd < 0)
			continue;
		if (xioctl(mfd, MEDIA_IOC_DEVICE_INFO, &m) || strcmp(m.model, "s5l8720-h264")) {
			close(mfd);
			mfd = -1;
		}
	}
	if (vfd < 0 || mfd < 0) {
		fprintf(stderr, "no s5l8720-h264 video/media device\n");
		exit(1);
	}
}

static void show_setup(const struct sps *s);

static void v4l2_setup(const struct sps *s, FILE *fo)
{
	struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	struct v4l2_requestbuffers rb = { .memory = V4L2_MEMORY_MMAP };
	struct v4l2_buffer b;
	int i, type;

	v4l2_fo = fo;
	v4l2_open();
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_H264_SLICE;
	f.fmt.pix.width = pic_w;
	f.fmt.pix.height = pic_h;
	f.fmt.pix.sizeimage = 512 * 1024;
	if (xioctl(vfd, VIDIOC_S_FMT, &f))
		DIE("S_FMT");
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(vfd, VIDIOC_G_FMT, &f))
		DIE("G_FMT");
	cap_fmt = f.fmt.pix;
	printf("capture format %.4s %ux%u stride %u size %u\n",
	       (char *)&cap_fmt.pixelformat, cap_fmt.width, cap_fmt.height,
	       cap_fmt.bytesperline, cap_fmt.sizeimage);

	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	rb.count = 1;
	if (xioctl(vfd, VIDIOC_REQBUFS, &rb))
		DIE("REQBUFS out");
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	b.memory = V4L2_MEMORY_MMAP;
	if (xioctl(vfd, VIDIOC_QUERYBUF, &b))
		DIE("QUERYBUF out");
	out_map = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, b.m.offset);

	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	rb.count = s->max_ref_frames + 3 > NCAP ? NCAP : s->max_ref_frames + 3;
	if (xioctl(vfd, VIDIOC_REQBUFS, &rb))
		DIE("REQBUFS cap");
	ncap = rb.count;
	for (i = 0; i < ncap; i++) {
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		if (xioctl(vfd, VIDIOC_QUERYBUF, &b))
			DIE("QUERYBUF cap");
		cap[i].map = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED,
				  vfd, b.m.offset);
		if (out_map == MAP_FAILED || cap[i].map == MAP_FAILED)
			DIE("mmap");
		if (opt_mark >= 0)
			memset(cap[i].map, opt_mark, b.length);
		if (xioctl(vfd, VIDIOC_QBUF, &b))
			DIE("QBUF cap");
	}
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (xioctl(vfd, VIDIOC_STREAMON, &type))
		DIE("STREAMON out");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(vfd, VIDIOC_STREAMON, &type))
		DIE("STREAMON cap");
	if (xioctl(mfd, MEDIA_IOC_REQUEST_ALLOC, &req_fd))
		DIE("REQUEST_ALLOC");
	if (opt_show)
		show_setup(s);
	if (opt_annexb) {
		struct v4l2_control sc = { .id = V4L2_CID_STATELESS_H264_START_CODE,
					   .value = V4L2_STATELESS_H264_START_CODE_ANNEX_B };

		if (xioctl(vfd, VIDIOC_S_CTRL, &sc))
			DIE("start code control");
	}
}

/*
 * -show: every decoded picture goes to the scaler (s5l8720-scaler) as a
 * dmabuf, no copy, is converted to XRGB at the largest size that fits the
 * 320x480 screen, and is copied into the framebuffer. Pictures are shown
 * in decoding order, so use streams without B frames.
 */
static int sfd = -1, cap_dmabuf[NCAP], show_w, show_h, show_x, show_y, shown;
static u8 *fb, *sc_map;
static u32 sc_bpl;
static double t_scale, t_copy, t_show0;

static void show_setup(const struct sps *s)
{
	struct v4l2_format f;
	struct v4l2_selection sel = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
				      .target = V4L2_SEL_TGT_CROP };
	struct v4l2_requestbuffers rb;
	struct v4l2_buffer b;
	char path[32];
	int vis_w = pic_w - 2 * (s->crop[0] + s->crop[1]);
	int vis_h = pic_h - 2 * (s->crop[2] + s->crop[3]);
	int i, type, fbfd;

	for (i = 0; i < 8 && sfd < 0; i++) {
		struct v4l2_capability c;

		snprintf(path, sizeof(path), "/dev/video%d", i);
		sfd = open(path, O_RDWR);
		if (sfd < 0)
			continue;
		if (xioctl(sfd, VIDIOC_QUERYCAP, &c) || strcmp((char *)c.driver, "s5l8720-scaler")) {
			close(sfd);
			sfd = -1;
		}
	}
	if (sfd < 0) {
		fprintf(stderr, "no scaler\n");
		exit(1);
	}
	show_w = 320;
	show_h = vis_h * 320 / vis_w;
	if (show_h > 480) {
		show_h = 480;
		show_w = vis_w * 480 / vis_h;
	}
	show_w &= ~1;
	show_h &= ~1;
	show_x = (320 - show_w) / 2;
	show_y = (480 - show_h) / 2;

	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	f.fmt.pix = cap_fmt;
	f.fmt.pix.priv = V4L2_PIX_FMT_PRIV_MAGIC;
	f.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
	f.fmt.pix.ycbcr_enc = V4L2_YCBCR_ENC_601;
	f.fmt.pix.quantization = V4L2_QUANTIZATION_LIM_RANGE;
	if (xioctl(sfd, VIDIOC_S_FMT, &f))
		DIE("scaler S_FMT out");
	sel.r.left = 2 * s->crop[0];
	sel.r.top = 2 * s->crop[2];
	sel.r.width = vis_w;
	sel.r.height = vis_h;
	if (xioctl(sfd, VIDIOC_S_SELECTION, &sel))
		DIE("scaler crop");
	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_XBGR32;
	f.fmt.pix.width = show_w;
	f.fmt.pix.height = show_h;
	if (xioctl(sfd, VIDIOC_S_FMT, &f))
		DIE("scaler S_FMT cap");
	sc_bpl = f.fmt.pix.bytesperline;
	printf("show: %dx%d (crop %d,%d %dx%d of %ux%u) -> %dx%d at %d,%d\n", vis_w,
	       vis_h, sel.r.left, sel.r.top, sel.r.width, sel.r.height,
	       cap_fmt.width, cap_fmt.height, show_w, show_h, show_x, show_y);

	memset(&rb, 0, sizeof(rb));
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	rb.memory = V4L2_MEMORY_DMABUF;
	rb.count = 1;
	if (xioctl(sfd, VIDIOC_REQBUFS, &rb))
		DIE("scaler REQBUFS out");
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	rb.memory = V4L2_MEMORY_MMAP;
	rb.count = 1;
	if (xioctl(sfd, VIDIOC_REQBUFS, &rb))
		DIE("scaler REQBUFS cap");
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	if (xioctl(sfd, VIDIOC_QUERYBUF, &b))
		DIE("scaler QUERYBUF");
	sc_map = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, b.m.offset);
	for (i = 0; i < ncap; i++) {
		struct v4l2_exportbuffer e = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
					       .index = i, .flags = O_RDWR };

		if (xioctl(vfd, VIDIOC_EXPBUF, &e))
			DIE("EXPBUF");
		cap_dmabuf[i] = e.fd;
	}
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (xioctl(sfd, VIDIOC_STREAMON, &type))
		DIE("scaler STREAMON");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(sfd, VIDIOC_STREAMON, &type))
		DIE("scaler STREAMON");

	fbfd = open("/dev/fb0", O_RDWR);
	fb = mmap(0, 320 * 480 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
	if (fbfd < 0 || fb == MAP_FAILED || sc_map == MAP_FAILED)
		DIE("framebuffer");
	memset(fb, 0, 320 * 480 * 4);
	t_show0 = now_ms();
}

static void show_frame(int idx)
{
	struct v4l2_buffer b;
	double t0 = now_ms(), t1;
	int y;

	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	b.memory = V4L2_MEMORY_DMABUF;
	b.m.fd = cap_dmabuf[idx];
	b.bytesused = cap_fmt.sizeimage;
	if (xioctl(sfd, VIDIOC_QBUF, &b))
		DIE("scaler QBUF out");
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	if (xioctl(sfd, VIDIOC_QBUF, &b))
		DIE("scaler QBUF cap");
	if (xioctl(sfd, VIDIOC_DQBUF, &b))
		DIE("scaler DQBUF cap");
	if (b.flags & V4L2_BUF_FLAG_ERROR)
		fprintf(stderr, "scaler job failed\n");
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	b.memory = V4L2_MEMORY_DMABUF;
	if (xioctl(sfd, VIDIOC_DQBUF, &b))
		DIE("scaler DQBUF out");
	t1 = now_ms();
	for (y = 0; y < show_h; y++)
		memcpy(fb + ((show_y + y) * 320 + show_x) * 4, sc_map + y * sc_bpl,
		       show_w * 4);
	t_scale += t1 - t0;
	t_copy += now_ms() - t1;
	shown++;
	if (opt_fps) {
		double due = t_show0 + shown * 1000.0 / opt_fps, n = now_ms();

		if (due > n)
			usleep((due - n) * 1000);
	}
}

/* Take finished pictures; give back the buffers nothing refers to any more. */
static void v4l2_drain(void)
{
	struct v4l2_buffer b;
	int k, j;

	for (;;) {
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		if (xioctl(vfd, VIDIOC_DQBUF, &b))
			break;
		cap[b.index].out = 1;
		cap[b.index].ts = b.timestamp.tv_sec * 1000000UL + b.timestamp.tv_usec;
		if (opt_show) {
			show_frame(b.index);
		} else {
			fwrite(cap[b.index].map, 1, luma_sz, v4l2_fo);
			fwrite(cap[b.index].map + cap_fmt.bytesperline * cap_fmt.height,
			       1, luma_sz / 2, v4l2_fo);
		}
		cap_written++;
		if (b.flags & V4L2_BUF_FLAG_ERROR)
			cap_errors++;
	}
	for (k = 0; k < ncap; k++) {
		if (!cap[k].out)
			continue;
		for (j = 0; j < NPIC; j++)
			if (dpb[j].used && dpb[j].ts == cap[k].ts)
				break;
		if (j < NPIC)
			continue;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = k;
		if (xioctl(vfd, VIDIOC_QBUF, &b))
			DIE("QBUF cap");
		cap[k].out = 0;
	}
}

/* One slice as one request. Returns 0, or 1 if the driver reported an error. */
static int v4l2_slice(const struct sps *s, const struct pps *p,
		      const struct slice *h, struct pic *list[2][33], int n[2],
		      const struct nal *nal, int hold, double *ms)
{
	static struct v4l2_ctrl_h264_sps sps;
	static struct v4l2_ctrl_h264_pps pps;
	static struct v4l2_ctrl_h264_slice_params sl;
	static struct v4l2_ctrl_h264_decode_params dec;
	static struct v4l2_ctrl_h264_pred_weights pw;
	static struct v4l2_ctrl_h264_scaling_matrix sm;
	struct v4l2_ext_control c[6];
	struct v4l2_ext_controls cs = { .which = V4L2_CTRL_WHICH_REQUEST_VAL,
					.request_fd = req_fd, .count = 5, .controls = c };
	struct pollfd pfd = { .fd = req_fd, .events = POLLPRI };
	struct v4l2_buffer b;
	int map[NPIC], nd = 0, i, j, l, err;
	double t0;

	memset(&sps, 0, sizeof(sps));
	sps.profile_idc = s->profile_idc;
	for (i = 0; i < 6; i++)
		if (s->constraint & (0x80 >> i))
			sps.constraint_set_flags |= 1 << i;
	sps.level_idc = s->level_idc;
	sps.seq_parameter_set_id = s->id;
	sps.chroma_format_idc = s->chroma_format_idc;
	sps.log2_max_frame_num_minus4 = s->log2_max_frame_num - 4;
	sps.pic_order_cnt_type = s->poc_type;
	if (s->poc_type == 0)
		sps.log2_max_pic_order_cnt_lsb_minus4 = s->log2_max_poc_lsb - 4;
	sps.max_num_ref_frames = s->max_ref_frames;
	sps.num_ref_frames_in_pic_order_cnt_cycle = s->poc_cycle;
	for (i = 0; i < s->poc_cycle && i < 255; i++)
		sps.offset_for_ref_frame[i] = s->off_ref_frame[i];
	sps.offset_for_non_ref_pic = s->off_non_ref;
	sps.offset_for_top_to_bottom_field = s->off_top_bottom;
	sps.pic_width_in_mbs_minus1 = s->width_mbs - 1;
	sps.pic_height_in_map_units_minus1 = s->height_map_units - 1;
	sps.flags = (s->delta_always_zero ? V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO : 0) |
		    (s->gaps ? V4L2_H264_SPS_FLAG_GAPS_IN_FRAME_NUM_VALUE_ALLOWED : 0) |
		    (s->frame_mbs_only ? V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY : 0) |
		    (s->mbaff ? V4L2_H264_SPS_FLAG_MB_ADAPTIVE_FRAME_FIELD : 0) |
		    (s->direct_8x8 ? V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE : 0);

	memset(&pps, 0, sizeof(pps));
	pps.pic_parameter_set_id = p->id;
	pps.seq_parameter_set_id = p->sps_id;
	pps.num_ref_idx_l0_default_active_minus1 = p->ref_default[0] - 1;
	pps.num_ref_idx_l1_default_active_minus1 = p->ref_default[1] - 1;
	pps.weighted_bipred_idc = p->weighted_bipred;
	pps.pic_init_qp_minus26 = p->init_qp;
	pps.pic_init_qs_minus26 = p->init_qs;
	pps.chroma_qp_index_offset = p->chroma_qp_off;
	pps.second_chroma_qp_index_offset = p->chroma_qp_off2;
	pps.flags = (p->cabac ? V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE : 0) |
		    (p->bottom_field_poc ? V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT : 0) |
		    (p->weighted_pred ? V4L2_H264_PPS_FLAG_WEIGHTED_PRED : 0) |
		    (p->deblock_ctrl ? V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT : 0) |
		    (p->constrained_intra ? V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED : 0) |
		    (p->redundant_pic_cnt ? V4L2_H264_PPS_FLAG_REDUNDANT_PIC_CNT_PRESENT : 0) |
		    (p->transform_8x8 ? V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE : 0) |
		    (p->any_matrix ? V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT : 0);
	memset(&sm, 16, sizeof(sm));
	for (i = 0; i < 6; i++)
		memcpy(sm.scaling_list_4x4[i], p->sl[i], 16);
	memcpy(sm.scaling_list_8x8[0], p->sl[6], 64);
	memcpy(sm.scaling_list_8x8[1], p->sl[7], 64);

	memset(&dec, 0, sizeof(dec));
	for (j = 0; j < NPIC; j++) {
		struct pic *q = &dpb[j];
		struct v4l2_h264_dpb_entry *e = &dec.dpb[nd];

		map[j] = 0xff;
		if (!q->used || q == cur || !q->ref || nd == V4L2_H264_NUM_DPB_ENTRIES)
			continue;
		e->reference_ts = q->ts * 1000ULL;
		e->frame_num = q->frame_num;
		e->pic_num = q->ref == 2 ? q->long_idx : q->frame_num_wrap;
		e->fields = V4L2_H264_FRAME_REF;
		e->top_field_order_cnt = q->top_poc;
		e->bottom_field_order_cnt = q->bot_poc;
		e->flags = V4L2_H264_DPB_ENTRY_FLAG_VALID | V4L2_H264_DPB_ENTRY_FLAG_ACTIVE |
			   (q->ref == 2 ? V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM : 0);
		map[j] = nd++;
	}
	dec.nal_ref_idc = h->nal_ref_idc;
	dec.frame_num = h->frame_num;
	dec.top_field_order_cnt = cur->top_poc;
	dec.bottom_field_order_cnt = cur->bot_poc;
	dec.idr_pic_id = h->idr_pic_id;
	dec.pic_order_cnt_lsb = h->poc_lsb;
	dec.delta_pic_order_cnt_bottom = h->delta_poc_bottom;
	dec.delta_pic_order_cnt0 = h->delta_poc[0];
	dec.delta_pic_order_cnt1 = h->delta_poc[1];
	dec.flags = (h->nal_type == 5 ? V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC : 0) |
		    (h->type == SL_P ? V4L2_H264_DECODE_PARAM_FLAG_PFRAME : 0) |
		    (h->type == SL_B ? V4L2_H264_DECODE_PARAM_FLAG_BFRAME : 0);

	memset(&sl, 0, sizeof(sl));
	sl.header_bit_size = h->header_bits;
	sl.first_mb_in_slice = h->first_mb;
	sl.slice_type = h->type;
	sl.redundant_pic_cnt = h->redundant_pic_cnt;
	sl.cabac_init_idc = h->cabac_init_idc;
	sl.slice_qp_delta = h->qp_delta;
	sl.slice_qs_delta = h->qs_delta;
	sl.disable_deblocking_filter_idc = h->disable_deblock;
	sl.slice_alpha_c0_offset_div2 = h->alpha_div2;
	sl.slice_beta_offset_div2 = h->beta_div2;
	sl.num_ref_idx_l0_active_minus1 = h->num_ref[0] - 1;
	sl.num_ref_idx_l1_active_minus1 = h->num_ref[1] - 1;
	for (l = 0; l < 2; l++)
		for (i = 0; i < 32; i++) {
			struct v4l2_h264_reference *r = l ? &sl.ref_pic_list1[i] :
							    &sl.ref_pic_list0[i];

			r->fields = V4L2_H264_FRAME_REF;
			r->index = i < n[l] && list[l][i] ? map[list[l][i] - dpb] : 0xff;
		}
	sl.flags = h->direct_spatial ? V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED : 0;

	memset(&pw, 0, sizeof(pw));
	pw.luma_log2_weight_denom = h->luma_denom;
	pw.chroma_log2_weight_denom = h->chroma_denom;
	for (l = 0; l < 2; l++)
		for (i = 0; i < 32; i++) {
			pw.weight_factors[l].luma_weight[i] = h->lw[l][i];
			pw.weight_factors[l].luma_offset[i] = h->lo[l][i];
			for (j = 0; j < 2; j++) {
				pw.weight_factors[l].chroma_weight[i][j] = h->cw[l][i][j];
				pw.weight_factors[l].chroma_offset[i][j] = h->co[l][i][j];
			}
		}

	memset(c, 0, sizeof(c));
	c[0].id = V4L2_CID_STATELESS_H264_SPS; c[0].size = sizeof(sps); c[0].ptr = &sps;
	c[1].id = V4L2_CID_STATELESS_H264_PPS; c[1].size = sizeof(pps); c[1].ptr = &pps;
	c[2].id = V4L2_CID_STATELESS_H264_SLICE_PARAMS; c[2].size = sizeof(sl); c[2].ptr = &sl;
	c[3].id = V4L2_CID_STATELESS_H264_DECODE_PARAMS; c[3].size = sizeof(dec); c[3].ptr = &dec;
	c[4].id = V4L2_CID_STATELESS_H264_PRED_WEIGHTS; c[4].size = sizeof(pw); c[4].ptr = &pw;
	if (p->any_matrix) {
		c[5].id = V4L2_CID_STATELESS_H264_SCALING_MATRIX;
		c[5].size = sizeof(sm);
		c[5].ptr = &sm;
		cs.count = 6;
	}
	if (xioctl(vfd, VIDIOC_S_EXT_CTRLS, &cs)) {
		fprintf(stderr, "S_EXT_CTRLS: %s (control %u)\n", strerror(errno), cs.error_idx);
		exit(1);
	}

	memcpy(out_map, "\0\0\1", 3);
	memcpy(out_map + 3 * opt_annexb, nal->p, nal->len);
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	b.memory = V4L2_MEMORY_MMAP;
	b.bytesused = nal->len + 3 * opt_annexb;
	b.flags = V4L2_BUF_FLAG_REQUEST_FD | (hold ? V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF : 0);
	b.request_fd = req_fd;
	b.timestamp.tv_sec = cur->ts / 1000000;
	b.timestamp.tv_usec = cur->ts % 1000000;
	t0 = now_ms();
	if (xioctl(vfd, VIDIOC_QBUF, &b))
		DIE("QBUF out");
	if (xioctl(req_fd, MEDIA_REQUEST_IOC_QUEUE, NULL))
		DIE("REQUEST_QUEUE");
	if (poll(&pfd, 1, 2000) != 1) {
		fprintf(stderr, "request did not complete\n");
		exit(1);
	}
	*ms = now_ms() - t0;
	memset(&b, 0, sizeof(b));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	b.memory = V4L2_MEMORY_MMAP;
	if (xioctl(vfd, VIDIOC_DQBUF, &b))
		DIE("DQBUF out");
	err = !!(b.flags & V4L2_BUF_FLAG_ERROR);
	if (xioctl(req_fd, MEDIA_REQUEST_IOC_REINIT, NULL))
		DIE("REQUEST_REINIT");
	v4l2_drain();
	return err;
}

static void v4l2_finish(void)
{
	struct v4l2_decoder_cmd cmd = { .cmd = V4L2_DEC_CMD_FLUSH };
	int type, i;

	if (vfd < 0)
		return;
	if (xioctl(vfd, VIDIOC_DECODER_CMD, &cmd))
		perror("DECODER_CMD flush");
	for (i = 0; i < NPIC; i++)
		dpb[i].used = 0;
	v4l2_drain();
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	xioctl(vfd, VIDIOC_STREAMOFF, &type);
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	xioctl(vfd, VIDIOC_STREAMOFF, &type);
	printf("driver: %d pictures out, %d flagged in error\n", cap_written, cap_errors);
	if (shown)
		printf("shown: %d pictures in %.0f ms (%.1f per second); scaler %.2f ms, copy %.2f ms per picture\n",
		       shown, now_ms() - t_show0, shown * 1000.0 / (now_ms() - t_show0),
		       t_scale / shown, t_copy / shown);
}

static struct nal nals[20000];

static int cmd_dec(const char *in, const char *out, int maxpics)
{
	u32 len, off = 0;
	u8 *d = load(in, &len), *rb = malloc(len + 16);
	int nn = split_nals(d, len, nals, 20000), i, npics = 0, first = 1;
	struct slice h, last = { 0 };
	struct poc_state st = { 0 };
	const struct sps *s = NULL;
	const struct pps *p = NULL;
	FILE *fo = fopen(out, "wb");
	double total = 0, ms;
	int nslices = 0, errors = 0, idr_count = 0, rep, again_bad = 0;
	struct pic *list[2][33];
	int n[2];

	if (!fo) {
		perror(out);
		return 1;
	}
	if (!use_v4l2) {
		if (hw_reset_all() < 0) {
			fprintf(stderr, "full reset failed\n");
			return 1;
		}
		hw_session();
	}

	for (i = 0; i <= nn; i++) {
		struct rd r = { 0 };
		int type = i < nn ? nals[i].p[0] & 0x1f : 0;
		int ref_idc = i < nn ? nals[i].p[0] >> 5 & 3 : 0;
		int newpic = 0, hdr;
		u32 phys;

		if (i < nn && type != 1 && type != 5 && type != 7 && type != 8)
			continue;
		if (i < nn) {
			r.p = rb;
			r.nbits = to_rbsp(nals[i].p, nals[i].len, rb) * 8;
		}
		if (type == 7) {
			struct sps t;

			if (!parse_sps(&r, &t))
				spss[t.id] = t;
			continue;
		}
		if (type == 8) {
			struct pps t;

			if (!parse_pps(&r, &t))
				ppss[t.id] = t;
			continue;
		}
		if (i < nn) {
			if (parse_slice(&r, &h, type, ref_idc)) {
				fprintf(stderr, "nal %d: bad slice header\n", i);
				continue;
			}
			newpic = !cur || h.first_mb == 0 ||
				 h.frame_num != last.frame_num ||
				 h.pps_id != last.pps_id ||
				 h.nal_type != last.nal_type ||
				 h.poc_lsb != last.poc_lsb ||
				 h.idr_pic_id != last.idr_pic_id ||
				 (h.nal_ref_idc != 0) != (last.nal_ref_idc != 0);
		}
		if (cur && (newpic || i == nn)) {
			/* finish the picture: write it out, mark references */
			if (!use_v4l2) {
				fwrite(mem + slot_luma(cur->slot), 1, luma_sz, fo);
				fwrite(mem + slot_chroma(cur->slot), 1, luma_sz / 2, fo);
			}
			idr_count += last.nal_type == 5;
			printf("order %d %d\n", idr_count, cur->poc);
			if (verbose)
				printf("pic %d: frame_num %d poc %d slot %d %s\n",
				       npics, cur->frame_num, cur->poc, cur->slot,
				       last.nal_ref_idc ? "ref" : "");
			mark_picture(s, &last);
			if (!cur->ref) {
				cur->used = 0;
				slot_used[cur->slot] = 0;
			}
			cur = NULL;
			npics++;
		}
		if (i == nn || (maxpics && npics >= maxpics))
			break;
		p = &ppss[h.pps_id];
		s = &spss[p->sps_id];
		if (h.field_pic || s->mbaff) {
			fprintf(stderr, "interlaced coding not handled by this tool\n");
			break;
		}
		if (first) {
			pic_w = s->width_mbs * 16;
			pic_h = s->height_map_units * (2 - s->frame_mbs_only) * 16;
			luma_sz = pic_w * pic_h;
			slot_sz = (K1(luma_sz) + 2 * K1(luma_sz / 2) + 0xc00 + 0xfff) & ~0xfffu;
			nslots = (MEM_SIZE - M_PICS) / slot_sz;
			if (nslots > 20)
				nslots = 20;
			printf("%ux%u profile %d level %d %s refs %d poc type %d, %d slots\n",
			       pic_w, pic_h, s->profile_idc, s->level_idc,
			       p->cabac ? "CABAC" : "CAVLC", s->max_ref_frames,
			       s->poc_type, nslots);
			if (use_v4l2) {
				v4l2_setup(s, fo);
				nslots = 20;
			} else {
				memset(mem + M_NMV, 0, 0xc000);
			}
			first = 0;
		}
		if (newpic) {
			int j, k;

			if (h.nal_type == 5)
				for (j = 0; j < NPIC; j++)
					if (dpb[j].used)
						unref(&dpb[j]);
			for (j = 0; j < NPIC && dpb[j].used; j++)
				;
			for (k = 0; !use_v4l2 && k < nslots && slot_used[k]; k++)
				;
			if (j == NPIC || k == nslots) {
				fprintf(stderr, "no free picture slot\n");
				break;
			}
			cur = &dpb[j];
			memset(cur, 0, sizeof(*cur));
			cur->used = 1;
			cur->slot = k;
			slot_used[k] = !use_v4l2;
			cur->ts = ++ts_counter;
			cur->frame_num = h.frame_num;
			calc_poc(s, &h, &st, cur);
			if (opt_mark >= 0 && !use_v4l2) {
				memset(mem + slot_luma(k), opt_mark, slot_sz);
			}
		}
		build_lists(s, &h, list, n);

		if (use_v4l2) {
			/*
			 * The picture is kept open only if its next slice
			 * follows directly; the core's flush command does not
			 * release a held picture while others are queued.
			 */
			int hold = 0, err;

			if (i + 1 < nn && ((nals[i + 1].p[0] & 0x1f) == 1 ||
					   (nals[i + 1].p[0] & 0x1f) == 5)) {
				struct rd nr = { .p = rb };
				struct slice nh;

				nr.nbits = to_rbsp(nals[i + 1].p, nals[i + 1].len, rb) * 8;
				hold = !parse_slice(&nr, &nh, nals[i + 1].p[0] & 0x1f,
						    nals[i + 1].p[0] >> 5 & 3) &&
				       nh.first_mb != 0 && nh.frame_num == h.frame_num &&
				       nh.pps_id == h.pps_id && nh.nal_type == h.nal_type &&
				       nh.poc_lsb == h.poc_lsb && nh.idr_pic_id == h.idr_pic_id;
			}
			err = v4l2_slice(s, p, &h, list, n, &nals[i], hold, &ms);

			total += ms;
			nslices++;
			errors += err;
			if (verbose || err)
				printf("nal %d: type %d slice %c first_mb %d refs %d/%d: %s in %.2f ms\n",
				       i, type, "PBIpi"[h.type], h.first_mb, n[0], n[1],
				       err ? "ERROR" : "ok", ms);
			last = h;
			continue;
		}
		phys = put_nal(&nals[i], off);
		for (rep = 0; rep <= opt_again; rep++) {
		DELAY(1);
		hdr = hw_nal(phys, nals[i].len);
		DELAY(2);
		if (hdr != (nals[i].p[0] & 0x7f)) {
			fprintf(stderr, "nal %d: header read %x, expected %x\n",
				i, hdr, nals[i].p[0]);
			goto out;
		}
		if (opt_walk) {
			struct rd hr = { .hw = 1 };
			struct slice hh;

			parse_slice(&hr, &hh, type, ref_idc);
			if (memcmp(&hh, &h, sizeof(h)))
				fprintf(stderr, "nal %d: hardware header parse differs (bits %u/%u)\n",
					i, hh.header_bits, h.header_bits);
		} else {
			u32 left = h.header_bits;

			for (; left >= 32; left -= 32)
				rr(0x1400);
			if (left)
				rr(0x1400 + 4 * left);
		}
		DELAY(4);
		program_slice(s, p, &h, newpic, list, n);
		DELAY(8);
		{
			u32 status = run_slice(&ms), pos = rr(0x1070);

			total += ms;
			nslices++;
			if ((status & 0xff) != 1)
				errors++;
			if (rep && (status & 0xff) != 1)
				again_bad++;
			if (verbose || (status & 0xff) != 1)
				printf("nal %d: type %d slice %c first_mb %d qp %d refs %d/%d hdr %u bits: status %02x in %.2f ms, mb pos %08x\n",
				       i, type, "PBIpi"[h.type], h.first_mb,
				       26 + p->init_qp + h.qp_delta, n[0], n[1],
				       h.header_bits, status, ms, pos);
			if ((status & 0xff) != 1) {
				int rc = hw_reset_core();

				if (verbose)
					printf("  core reset: %d polls\n", rc);
			}
		}
		}
		last = h;
		off = (off + nals[i].len + 0x7ff) & ~0x3ffu;
		if (off + 0x10000 > 0x40000)
			off = 0;
	}
out:
	if (use_v4l2)
		v4l2_finish();
	fclose(fo);
	if (opt_again)
		printf("repeats: %d not clean\n", again_bad);
	printf("%d pictures, %d slices, %d not clean, %.2f ms per slice\n",
	       npics, nslices, errors, nslices ? total / nslices : 0);
	return 0;
}

static int cmd_bits(const char *in)
{
	u32 len;
	u8 *d = load(in, &len), *rb = malloc(len + 16);
	int nn = split_nals(d, len, nals, 20000), i, shown = 0;

	i = hw_reset_all();
	printf("full reset: %d polls\n", i);
	hw_session();
	for (i = 0; i < nn && shown < 12; i++) {
		int type = nals[i].p[0] & 0x1f, hdr, bad = 0, j;
		u32 rlen = to_rbsp(nals[i].p, nals[i].len, rb);
		u32 phys = put_nal(&nals[i], 0x123 + 0x400 * (i & 7));
		struct rd sr = { .p = rb, .nbits = rlen * 8 };
		struct rd hr = { .hw = 1 };
		u32 peek1, peek2;

		if (type != 7 && type != 8 && type != 1 && type != 5)
			continue;
		shown++;
		hdr = hw_nal(phys, nals[i].len);
		printf("nal %d: len %u (%u without emulation bytes), header %02x, hardware says %02x; 1508=%08x\n",
		       i, nals[i].len, rlen + 1, nals[i].p[0], hdr, rr(0x1508));
		peek1 = rr(0x1480);
		peek2 = rr(0x1480);
		printf("  peek %08x %08x, first bytes %02x%02x%02x%02x\n", peek1,
		       peek2, rb[0], rb[1], rb[2], rb[3]);
		/* whole payload byte by byte */
		for (j = 0; j < (int)rlen && j < 4096; j++) {
			u32 v = rr(0x1420);

			if (v != rb[j] && bad++ < 4)
				printf("  byte %d: hardware %02x, expected %02x (raw %02x)\n",
				       j, v, rb[j], nals[i].p[1 + j]);
		}
		printf("  %d bytes read through GETBITS(8), %d differ; 1508=%08x peek %08x\n",
		       j, bad, rr(0x1508), rr(0x1480));
		/* again, parsing through the hardware */
		hdr = hw_nal(phys, nals[i].len);
		if (type == 7) {
			struct sps a, b;

			parse_sps(&sr, &a);
			parse_sps(&hr, &b);
			printf("  SPS %dx%d MBs profile %d: hardware parse %s (bits %u/%u)\n",
			       a.width_mbs, a.height_map_units, a.profile_idc,
			       memcmp(&a, &b, sizeof(a)) ? "DIFFERS" : "same",
			       hr.count, sr.count);
			spss[a.id] = a;
		} else if (type == 8) {
			struct pps a, b;

			parse_pps(&sr, &a);
			parse_pps(&hr, &b);
			printf("  PPS cabac %d: hardware parse %s (bits %u/%u), more: 1508=%08x peek %08x\n",
			       a.cabac, memcmp(&a, &b, sizeof(a)) ? "DIFFERS" : "same",
			       hr.count, sr.count, rr(0x1508), rr(0x1480));
			ppss[a.id] = a;
		} else {
			struct slice a, b;

			if (parse_slice(&sr, &a, type, nals[i].p[0] >> 5 & 3))
				continue;
			parse_slice(&hr, &b, type, nals[i].p[0] >> 5 & 3);
			printf("  slice %c frame_num %d: hardware parse %s (bits %u/%u)\n",
			       "PBIpi"[a.type], a.frame_num,
			       memcmp(&a, &b, sizeof(a)) ? "DIFFERS" : "same",
			       hr.count, sr.count);
		}
	}
	return 0;
}

/* Read whole NALs in chunks of n bits, back to back, against software. */
static int cmd_rdtest(const char *in)
{
	static const int sizes[] = { 8, 13, 16, 24, 31, 32 };
	u32 len;
	u8 *d = load(in, &len), *rb = malloc(len + 16);
	int nn = split_nals(d, len, nals, 20000), i, k, mode;

	hw_reset_all();
	hw_session();
	for (mode = 0; mode < 3; mode++)
		for (k = 0; k < 6; k++) {
			int n = sizes[k], bad = 0, reads = 0, first = 1;

			for (i = 0; i < nn; i++) {
				u32 rlen = to_rbsp(nals[i].p, nals[i].len, rb);
				struct rd sr = { .p = rb, .nbits = rlen * 8 };
				u32 phys = put_nal(&nals[i], 0x400 * (i & 15) + (i & 3));

				if (rlen < 64)
					continue;
				hw_nal(phys, nals[i].len);
				while (sr.pos + n <= sr.nbits - 64) {
					u32 want = rd_u(&sr, n), st = 0, got;

					if (mode == 1)
						st = rr(0x1508);
					if (mode == 2)
						rr(0x1480);
					got = rr(0x1400 + (n & 31) * 4);
					reads++;
					if (got != want) {
						if (first)
							printf("  nal %d bit %u: got %08x want %08x (1508 before: %08x)\n",
							       i, sr.pos - n, got, want, st);
						first = 0;
						bad++;
						break;	/* out of step from here on */
					}
				}
			}
			printf("%s chunks of %2d bits: %d reads, %d NALs went wrong\n",
			       mode == 0 ? "back to back," : mode == 1 ?
			       "0x1508 read first," : "peek first,", n, reads, bad);
		}
	return 0;
}

static int cmd_probe(void)
{
	static const u32 regs[] = { 0x1000, 0x1004, 0x1008, 0x1070, 0x1074,
		0x10c0, 0x10c4, 0x10c8, 0x10d0, 0x10d4, 0x10d8, 0x10e0, 0x10fc,
		0x1200, 0x1204, 0x1508, 0x1600, 0x1628, 0x1804, 0x1808, 0x180c,
		0x1810, 0x1814, 0x1818 };
	unsigned i;
	int n;

	printf("version %08x, 0x3e000004 not touched\n", rr(0x10fc));
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
		printf("  %04x = %08x\n", regs[i], rr(regs[i]));
	wr(0x1008, 1);
	printf("0x1008 after writing 1: %08x\n", rr(0x1008));
	wr(0x1008, 0);
	wr(0x1004, 0xc);
	for (n = 0; n < 100000 && (rr(0x1004) & 1); n++)
		;
	printf("reset 0xc: %d polls, 0x1004 = %08x\n", n, rr(0x1004));
	wr(0x1004, 0x3e0);
	printf("reset 0x3e0: first read %08x", rr(0x1004));
	for (n = 0; n < 100000 && rr(0x1004); n++)
		;
	printf(", clear after %d polls\n", n);
	n = hw_reset_all();
	printf("full reset: %d polls, 0x1004 = %08x\n", n, rr(0x1004));
	wr(0x200, 0x123);
	wr(0x1200, 0x3fffff);
	printf("table write tests: 0x200 = %08x, 0x1200 = %08x\n", rr(0x200), rr(0x1200));
	wr(0x200, 0);
	return 0;
}

int main(int argc, char **argv)
{
	while (argc > 1 && argv[1][0] == '-') {
		if (!strcmp(argv[1], "-v"))
			verbose++;
		else if (!strcmp(argv[1], "-show"))
			opt_show = 1;
		else if (!strncmp(argv[1], "-fps=", 5))
			opt_fps = atoi(argv[1] + 5);
		else if (!strcmp(argv[1], "-annexb"))
			opt_annexb = 1;
		else if (!strcmp(argv[1], "-walk"))
			opt_walk = 1;
		else if (!strcmp(argv[1], "-nopulse"))
			opt_no_d8_pulse = 1;
		else if (!strncmp(argv[1], "-delay=", 7))
			opt_delay = strtol(argv[1] + 7, NULL, 0);
		else if (!strncmp(argv[1], "-us=", 4))
			opt_us = atoi(argv[1] + 4);
		else if (!strncmp(argv[1], "-again=", 7))
			opt_again = atoi(argv[1] + 7);
		else if (!strncmp(argv[1], "-mark=", 6))
			opt_mark = strtol(argv[1] + 6, NULL, 0);
		argv++;
		argc--;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: n72h264 [-v] [-walk] [-nopulse] [-mark=N] probe | bits FILE | rdtest FILE | dec FILE OUT [pictures] | v4l2 FILE OUT [pictures]\n");
		return 1;
	}
	if (!strcmp(argv[1], "v4l2") && argc > 3) {
		use_v4l2 = 1;
		return cmd_dec(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
	}
	map_all();
	if (!strcmp(argv[1], "probe"))
		return cmd_probe();
	if (!strcmp(argv[1], "bits") && argc > 2)
		return cmd_bits(argv[2]);
	if (!strcmp(argv[1], "rdtest") && argc > 2)
		return cmd_rdtest(argv[2]);
	if (!strcmp(argv[1], "dec") && argc > 3)
		return cmd_dec(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
	return 1;
}
