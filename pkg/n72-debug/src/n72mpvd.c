// SPDX-License-Identifier: GPL-2.0
/*
 * n72mpvd: drive the S5L8720's MPEG-4 Part 2 / H.263 decoder ("MPVD") from
 * userspace through /dev/mem, to find out how the hardware behaves before
 * the kernel driver is written (register notes: n72-ramboot/video/MPVD-HW.md).
 *
 *   n72mpvd probe               clocks on, wake-up, dump the registers
 *   n72mpvd v4l2 FILE OUT [n]   the same through the kernel driver
 *                               (s5l8720-mpvd, V4L2 stateful); touches no
 *                               register itself
 *   n72mpvd dec FILE OUT [n]    decode n pictures of an MPEG-4 elementary
 *                               stream (.m4v) or a raw H.263 stream; each
 *                               is written as the luma plane then the
 *                               chroma plane, as the hardware stored them
 *
 * Memory: the 3 MiB above the boot framebuffer (0x0fd00000..0x0fffffff),
 * outside the kernel's RAM, mapped uncached through /dev/mem.
 * Clock gates: 0x3c50004c bit 21 (PL-MPVD) and 0x3c500068 bit 3, clear = on.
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
#include <linux/i2c-dev.h>
#include <linux/videodev2.h>

typedef uint32_t u32;
typedef uint8_t u8;

#define MEM_PHYS	0x0fd00000
#define MEM_SIZE	0x00300000
#define M_STREAM	0x000000	/* 0x41000 */
#define M_USER		0x044000	/* 0x400 */
#define M_DP		0x048000	/* 0x40000 */
#define M_PICS		0x090000

enum { DDM, MP4, VLD, IQ, IMC, MI, NUNIT };
static const u32 unit_phys[NUNIT] = { 0x39600000, 0x39610000, 0x39630000,
				      0x39640000, 0x39650000, 0x39660000 };
static volatile u32 *unit[NUNIT], *clk, *vic1, *rst;
static u8 *mem;
static int verbose;
static int opt_skip = 1;	/* 1: read VLD + 4 * (bits & 31) as iOS; 0: nothing;
				 * 2: MP4+0xa0; 3: no read, the picture placed so
				 * that its data starts on a word (byte-aligned
				 * headers only) */
static int opt_matrix;		/* load these instead of the default matrices */
static u32 opt_ctl;		/* extra bits for MP4+0x10, to find what they do */
static int opt_exp;		/* careful mode: watch the block from outside, see decode() */
static int opt_vldstat;		/* careful mode: read and acknowledge the VLD status too */

/*
 * Raw accesses to this block have frozen the machine (a read the hardware
 * never answers stops the bus for good). So every step is announced on
 * stderr first, with a pause for it to get out, and its number is left in
 * the low nibble of the PMU's battery-backed register 0x6f, which the
 * kernel prints at the next boot ("PMU 0x6f xx: ...").
 */
static int pmu_fd = -1, opt_i2c = 0, opt_pmu = -1;
static int opt_fast;		/* no markers and no pauses: timing as in a driver */
static int opt_wait[4];		/* microseconds to spin at points 1 to 3 */
static int opt_wc[2];

static void spin(int point)
{
	struct timespec t;
	double end;

	if (!opt_wait[point])
		return;
	clock_gettime(CLOCK_MONOTONIC, &t);
	end = t.tv_sec * 1e6 + t.tv_nsec / 1e3 + opt_wait[point];
	do
		clock_gettime(CLOCK_MONOTONIC, &t);
	while (t.tv_sec * 1e6 + t.tv_nsec / 1e3 < end);
}
static u8 pmu_base;

static void crumb(int n, const char *what)
{
	u8 b[2] = { 0x6f, pmu_base | (n & 15) };

	if (opt_fast) {
		/* -wc=N,US: spin US microseconds at marker N (0: at every one) */
		if (opt_wc[1] && (!opt_wc[0] || opt_wc[0] == n)) {
			opt_wait[0] = opt_wc[1];
			spin(0);
		}
		return;
	}
	if (verbose || n == 0)
		fprintf(stderr, "step %d: %s\n", n, what);
	if (pmu_fd >= 0 && write(pmu_fd, b, 2) != 2)
		perror("PMU crumb");
	if (verbose)
		usleep(20000);
}

static void crumb_init(void)
{
	char path[32];
	u8 reg = 0x6f, v = 0;

	snprintf(path, sizeof(path), "/dev/i2c-%d", opt_i2c);
	pmu_fd = open(path, O_RDWR);
	if (pmu_fd < 0 || ioctl(pmu_fd, I2C_SLAVE_FORCE, 0x73) < 0 ||
	    write(pmu_fd, &reg, 1) != 1 || read(pmu_fd, &v, 1) != 1) {
		perror("PMU (no crumbs)");
		pmu_fd = -1;
		return;
	}
	pmu_base = v & 0x60;
	if (opt_pmu >= 0)
		pmu_base = opt_pmu & 0x60;
	fprintf(stderr, "PMU 0x6f was %02x\n", v);
}

static u32 rr(int u, u32 o) { return unit[u][o / 4]; }
static void wr(int u, u32 o, u32 v) { unit[u][o / 4] = v; }

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void map_all(void)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC), i;

	if (fd < 0) {
		perror("/dev/mem");
		exit(1);
	}
	clk = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x3c500000);
	mem = mmap(0, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, MEM_PHYS);
	vic1 = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x38e01000);
	rst = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x3e000000);
	/* the IQ window is two pages: its registers start at 0x1200 */
	for (i = 0; i < NUNIT; i++)
		unit[i] = mmap(0, 0x2000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
			       unit_phys[i]);
	if (clk == MAP_FAILED || mem == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	clk[0x4c / 4] &= ~(1u << 21);
	clk[0x68 / 4] &= ~(1u << 3);
}

/*
 * With DDM status 0x40 the VLD unit must not be touched: iOS skips it
 * ("rdar://problem/6721207"), and a read of its status then froze the
 * machine here.
 */
static void ack_all(int skip_vld)
{
	wr(MP4, 0x00, 0xffffffff);
	wr(IMC, 0x00, 0xffffffff);
	if (!skip_vld)
		wr(VLD, 0x100, 0xffffffff);
	wr(MI, 0x00, 0xffffffff);
	wr(DDM, 0x00, 0xffffffff);
}

static int vld_stuck;

/*
 * 0x3e000004 chooses which decoder has the memory path: iOS has 1 there for
 * the H.264 block (its driver writes it, "the AXI bus") and 0 exactly while
 * the MPVD gate is open (sampled under iOS: 19451 samples with 0 against
 * 19452 with the gate open, of 700000). With 1 the MI unit fetches nothing.
 */
static int opt_axi = 0, opt_rst8 = -1;

static int hw_wake(void)
{
	u32 v;

	static int said;

	if (!said++)
		fprintf(stderr, "reset block: +0 %08x, +4 %08x -> %d, +8 %08x\n",
			rst[0], rst[1], opt_axi, rst[2]);
	if (opt_axi >= 0)
		rst[1] = opt_axi;
	if (opt_rst8 >= 0)
		rst[2] = opt_rst8;

	wr(DDM, 0x2c, 2);
	v = rr(DDM, 0x2c);
	wr(DDM, 0x1c, 0xffffffff);
	wr(DDM, 0x0c, 0);
	ack_all(0);
	return (v & 2) ? 0 : -1;
}

static void hw_sleep(void)
{
	wr(DDM, 0x1c, 0xffffffff);
	ack_all(vld_stuck);
	wr(DDM, 0x2c, 0);
	if (opt_axi >= 0)
		rst[1] = 1;	/* back to the H.264 block */
}

/* ---- bit reader and headers ---- */

struct rd { const u8 *p; u32 nbits, pos; };

static u32 gb(struct rd *r, int n)
{
	u32 v = 0;

	while (n--) {
		v <<= 1;
		if (r->pos < r->nbits)
			v |= (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
		r->pos++;
	}
	return v;
}

struct vol {
	int valid, verid, shape, vti_res, vti_bits, width, height;
	int interlaced, sprite, quant_precision, quant_type, quarter_sample;
	int resync_disable, data_partitioned, rvlc, newpred, reduced_res;
	int short_header, load_intra, load_inter;
	u8 intra[64], inter[64];	/* raster */
};

struct vop {
	int type, time_inc, coded, rounding, intra_dc_thr, quant, fcode_f, fcode_b;
	int num_gobs, mbs_per_gob;
	u32 header_bits;
};

static const u8 zigzag[64] = {
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
/* the default matrices as iOS's driver loads them, raster order */
static const u8 def_intra[64] = {
	8, 17, 18, 19, 21, 23, 25, 27, 17, 18, 19, 21, 23, 25, 27, 28,
	20, 21, 22, 23, 24, 26, 28, 30, 21, 22, 23, 24, 26, 28, 30, 32,
	22, 23, 24, 26, 28, 30, 32, 35, 23, 24, 26, 28, 30, 32, 35, 38,
	25, 26, 28, 30, 32, 35, 38, 41, 27, 28, 30, 32, 35, 38, 41, 45 };
static const u8 def_inter[64] = {
	16, 17, 18, 19, 20, 21, 22, 23, 17, 18, 19, 20, 21, 22, 23, 24,
	18, 19, 20, 21, 22, 23, 24, 25, 19, 20, 21, 22, 23, 24, 26, 27,
	20, 21, 22, 23, 25, 26, 27, 28, 21, 22, 23, 24, 26, 27, 28, 30,
	22, 23, 24, 26, 27, 28, 30, 31, 23, 24, 25, 27, 28, 30, 31, 33 };

static void read_matrix(struct rd *r, u8 *m)
{
	int i, last = 0, v;

	for (i = 0; i < 64; i++) {
		v = gb(r, 8);
		if (!v)
			break;
		m[zigzag[i]] = last = v;
	}
	for (; i < 64; i++)
		m[zigzag[i]] = last;
}

/* r is just past the VOL start code */
static int parse_vol(struct rd *r, struct vol *v)
{
	int n;

	memset(v, 0, sizeof(*v));
	memcpy(v->intra, def_intra, 64);
	memcpy(v->inter, def_inter, 64);
	gb(r, 1);				/* random_accessible_vol */
	gb(r, 8);				/* video_object_type_indication */
	v->verid = 1;
	if (gb(r, 1)) {
		v->verid = gb(r, 4);
		gb(r, 3);
	}
	if (gb(r, 4) == 15)
		gb(r, 16);
	if (gb(r, 1)) {				/* vol_control_parameters */
		gb(r, 3);
		if (gb(r, 1))
			gb(r, 79);
	}
	v->shape = gb(r, 2);
	if (v->shape)
		return -1;
	gb(r, 1);
	v->vti_res = gb(r, 16);
	gb(r, 1);
	for (n = v->vti_res - 1, v->vti_bits = 0; n > 0; n >>= 1)
		v->vti_bits++;
	if (!v->vti_bits)
		v->vti_bits = 1;
	if (gb(r, 1))
		gb(r, v->vti_bits);
	gb(r, 1);
	v->width = gb(r, 13);
	gb(r, 1);
	v->height = gb(r, 13);
	gb(r, 1);
	v->interlaced = gb(r, 1);
	gb(r, 1);				/* obmc_disable */
	v->sprite = gb(r, v->verid == 1 ? 1 : 2);
	if (v->sprite)
		return -1;
	v->quant_precision = 5;
	if (gb(r, 1)) {				/* not_8_bit */
		v->quant_precision = gb(r, 4);
		gb(r, 4);
	}
	v->quant_type = gb(r, 1);
	if (v->quant_type) {
		v->load_intra = gb(r, 1);
		if (v->load_intra)
			read_matrix(r, v->intra);
		v->load_inter = gb(r, 1);
		if (v->load_inter)
			read_matrix(r, v->inter);
	}
	if (v->verid != 1)
		v->quarter_sample = gb(r, 1);
	if (!gb(r, 1))				/* complexity_estimation_disable */
		return -1;
	v->resync_disable = gb(r, 1);
	v->data_partitioned = gb(r, 1);
	if (v->data_partitioned)
		v->rvlc = gb(r, 1);
	if (v->verid != 1) {
		v->newpred = gb(r, 1);
		v->reduced_res = gb(r, 1);
		if (v->newpred)
			return -1;
	}
	if (gb(r, 1))				/* scalability */
		return -1;
	v->valid = 1;
	return 0;
}

/* r is at the VOP start code */
static int parse_vop(struct rd *r, const struct vol *v, struct vop *p)
{
	memset(p, 0, sizeof(*p));
	gb(r, 32);
	p->type = gb(r, 2);
	while (gb(r, 1) && r->pos < r->nbits)
		;				/* modulo_time_base */
	gb(r, 1);
	p->time_inc = gb(r, v->vti_bits);
	gb(r, 1);
	p->coded = gb(r, 1);
	p->fcode_f = 1;
	if (!p->coded)
		return 0;
	if (p->type == 1)
		p->rounding = gb(r, 1);
	if (v->reduced_res && p->type < 2)
		gb(r, 1);
	p->intra_dc_thr = gb(r, 3);
	if (v->interlaced)
		gb(r, 2);
	p->quant = gb(r, v->quant_precision);
	if (p->type != 0)
		p->fcode_f = gb(r, 3);
	if (p->type == 2)
		p->fcode_b = gb(r, 3);
	p->header_bits = r->pos;
	return 0;
}

/* r is at the picture start code; fills the VOL the way iOS's plug-in does */
static int parse_h263(struct rd *r, struct vol *v, struct vop *p)
{
	static const int fmt[6][4] = { { 0 }, { 128, 96, 6, 8 }, { 176, 144, 9, 11 },
		{ 352, 288, 18, 22 }, { 704, 576, 18, 88 }, { 1408, 1152, 18, 352 } };
	int f;

	memset(p, 0, sizeof(*p));
	if (gb(r, 22) != 0x20)
		return -1;
	gb(r, 8);				/* temporal_reference */
	gb(r, 5);
	f = gb(r, 3);
	if (f < 1 || f > 5)
		return -1;
	p->type = gb(r, 1);
	if (gb(r, 4))				/* optional modes */
		return -1;
	p->quant = gb(r, 5);
	gb(r, 1);
	while (gb(r, 1) && r->pos < r->nbits)
		gb(r, 8);
	p->coded = 1;
	p->fcode_f = 1;
	p->num_gobs = fmt[f][2];
	p->mbs_per_gob = fmt[f][3];
	p->header_bits = r->pos;
	if (!v->valid) {
		memset(v, 0, sizeof(*v));
		memcpy(v->intra, def_intra, 64);
		memcpy(v->inter, def_inter, 64);
		v->width = fmt[f][0];
		v->height = fmt[f][1];
		v->short_header = 1;
		v->valid = 1;
	}
	return 0;
}

/* ---- decoding ---- */

static u32 mbw, mbh, luma_sz, pic_sz;

static u32 pic_luma(int k) { return M_PICS + k * pic_sz; }
static int opt_packed;		/* chroma right behind luma, as one NV12 buffer has it */
static int opt_refout;		/* first picture: reference = output */
static int opt_rlead;		/* raw mode: the picture this many bytes into the stream buffer */
static u32 pic_chroma(int k) { return pic_luma(k) + (opt_packed ? luma_sz : ((luma_sz + 0xfff) & ~0xfffu)); }

static int decode(const struct vol *v, const struct vop *p, const u8 *data,
		  u32 len, int ref, int out, double *ms)
{
	u32 stream = MEM_PHYS + M_STREAM, ddm = 0, mp4, vld, imc, mi, n, bits;
	u32 lead = 0, hbits = p->header_bits;
	double t0, t, hw_ms = 0;
	int i;

	if (opt_skip == 3) {
		if (hbits & 7) {
			printf("  %c-VOP: header of %u bits does not end on a byte, skipped\n",
			       "IPBS"[p->type], hbits);
			return -2;
		}
		lead = (4 - (hbits / 8) % 4) % 4;
		hbits += 8 * lead;
	}
	if (opt_rlead) {
		/* as the driver has to: any byte offset, counted in bits from
		 * the word the picture starts in */
		lead = opt_rlead & 3;
		stream += opt_rlead & ~3;
		hbits += 8 * lead;
	}
	memset(mem + M_STREAM, 0, 4 + opt_rlead);
	memcpy(mem + M_STREAM + (stream - MEM_PHYS - M_STREAM) + lead, data, len);
	memset(mem + M_STREAM + (stream - MEM_PHYS - M_STREAM) + lead + len, 0, 0x110);
	len += lead;
	/* iOS wakes the block for every picture and puts it to sleep after:
	 * without that the MI unit does not start on the next stream */
	crumb(15, "wake-up");
	if (hw_wake())
		fprintf(stderr, "wake-up: DDM clock control bit not set\n");
	spin(1);
	crumb(1, "static registers");

	/* static part, as iOS does it for every picture */
	wr(MI, 0x18, stream);
	wr(MI, 0x20, MEM_PHYS + M_USER);
	wr(MI, 0x24, MEM_PHYS + M_USER + 0x400);
	wr(MI, 0x78, MEM_PHYS + M_DP);
	wr(MI, 0x7c, 0x40000);
	wr(MI, 0x80, 0);
	wr(DDM, 0x10, 0x80000000);
	wr(MP4, 0x1c, 1);
	wr(DDM, 0x04, 0x142);
	wr(VLD, 0x104, 0x14);
	wr(MP4, 0x04, 0x3f);
	wr(MI, 0x04, 0x50);
	for (i = 0; i < 64; i++) {
		wr(IQ, 0x1200 + 4 * i, opt_matrix ? v->intra[i] : def_intra[i]);
		wr(IQ, 0x1300 + 4 * i, opt_matrix ? v->inter[i] : def_inter[i]);
	}

	crumb(2, "size and picture addresses");
	/* size and pictures */
	wr(MI, 0x6c, mbw << 16 | mbh);
	wr(DDM, 0x10, rr(DDM, 0x10) | (mbw - 1) << 16 | (mbh - 1) << 8);
	wr(MI, 0x10, 0x210);
	wr(MI, 0x2c, MEM_PHYS + pic_luma(ref));
	wr(MI, 0x30, 0);
	wr(MI, 0x34, MEM_PHYS + pic_chroma(ref));
	wr(MI, 0x38, 0);
	wr(MI, 0x3c, MEM_PHYS + pic_luma(out));
	wr(MI, 0x40, 0);
	wr(MI, 0x44, MEM_PHYS + pic_chroma(out));
	wr(MI, 0x48, 0);

	crumb(3, "picture registers");
	/* the picture */
	wr(IQ, 0x1804, 0x20 | (v->short_header ? 0x80 : 0) | v->quant_type << 8);
	wr(IMC, 0x10, 0xc02 | p->rounding << 2);
	n = p->type | p->fcode_f << 2 | p->fcode_b << 5 | p->intra_dc_thr << 11 |
	    v->quarter_sample << 17;
	if (v->short_header) {
		wr(MP4, 0x10, n | 0x400);
		wr(MP4, 0x14, p->quant | (p->mbs_per_gob - 1) << 6 |
		   (p->num_gobs - 1) << 15);
		wr(MP4, 0x34, 0);
		wr(MP4, 0x9c, 0);
	} else {
		for (bits = 0, n = mbw * mbh; n; n >>= 1)
			bits++;
		wr(MP4, 0x10, p->type | p->fcode_f << 2 | p->fcode_b << 5 |
		   p->intra_dc_thr << 11 | v->quarter_sample << 17 | opt_ctl);
		wr(MP4, 0x14, p->quant);
		wr(MP4, 0x34, 3);
		wr(MP4, 0x9c, v->vti_bits | bits << 4 | p->time_inc << 8);
	}
	wr(MP4, 0xa0, opt_skip == 2 ? p->header_bits & 31 : 0);
	wr(MP4, 0xa4, 0);
	wr(MP4, 0xa8, 0);
	wr(VLD, 0x100, 0x20);
	wr(MP4, 0x00, 4);
	wr(MI, 0x00, 0xffffffff);
	wr(MI, 0x18, stream + (hbits >> 5) * 4);
	wr(MI, 0x1c, stream + 0x103 + len);
	wr(VLD, 0x110, v->short_header ? 0x102 : 2);
	crumb(4, "MI command 3");
	wr(MI, 0x0c, 3);
	if (verbose > 1) {
		crumb(5, "reading MI and VLD status after the command");
		fprintf(stderr, "  MI:");
		for (n = 0; n <= 0x80; n += 4)
			fprintf(stderr, " %08x", rr(MI, n));
		fprintf(stderr, "\n  VLD 100: %08x %08x, DDM: %08x %08x %08x\n",
			rr(VLD, 0x100), rr(VLD, 0x110), rr(DDM, 0), rr(DDM, 8),
			rr(DDM, 0x10));
	}
	if (opt_exp) {
		/* under iOS MI+0x18 moves on as the unit fetches; if it has
		 * not, the bit reader has nothing and a read of it would hang */
		u32 at;
		int tries;

		if (!opt_fast)
			usleep(20000);
		for (tries = 0; tries < 2000 && rr(MI, 0x18) == stream + (hbits >> 5) * 4; tries++)
			;
		if (opt_fast && verbose)
			fprintf(stderr, "  MI moved after %d reads\n", tries);
		at = rr(MI, 0x18);
		if (verbose || at == stream + (hbits >> 5) * 4) {
			fprintf(stderr, "  MI fetch position %08x (programmed %08x): %s\n", at,
				stream + (hbits >> 5) * 4,
				at != stream + (hbits >> 5) * 4 ? "moving" : "NOT moving");
			usleep(30000);
		}
		if (at == stream + (hbits >> 5) * 4) {
			fprintf(stderr, "  the stream input is not fetching; stopping before any read of the bit reader\n");
			hw_sleep();
			return -3;
		}
	}
	/* the bits of the header in its last word: read away, as iOS */
	spin(2);
	if (opt_skip == 1) {
		crumb(6, "the read of VLD + 4 * (bits & 31)");
		rr(VLD, 4 * (hbits & 31));
	}
	spin(3);

	crumb(7, "start");
	t0 = now_ms();
	wr(MP4, 0x0c, 0xc);
	if (opt_exp) {
		/*
		 * Nothing of the block is read while it may be busy: a read it
		 * does not answer stops the machine (after a start that goes
		 * nowhere, every read of the VLD unit does). Its interrupt line
		 * at the VIC (0x2d: VIC1 bit 13, raw status) and the output
		 * picture tell whether it ran.
		 */
		u32 raw, changed = 0, k;

		do {
			raw = vic1[0x08 / 4];
			t = now_ms();
		} while (!(raw & (1 << 13)) && t - t0 < 1000);
		for (k = 0; k < luma_sz; k += 16)
			changed += mem[pic_luma(out) + k] != 0x80;
		hw_ms = t - t0;
		if (verbose || !(raw & (1 << 13))) {
			fprintf(stderr, "  after %.1f ms: VIC1 raw %08x (interrupt %s), %u of %u sampled output bytes changed\n",
				t - t0, raw, (raw & (1 << 13)) ? "RAISED" : "not raised",
				changed, luma_sz / 16);
			usleep(30000);
		}
		if (!(raw & (1 << 13))) {
			/* asleep the block reads 0 everywhere and nothing hangs
			 * (seen under iOS); the VLD unit is not touched */
			fprintf(stderr, "  the block never raised its interrupt; clock control off, DDM status was %08x\n",
				rr(DDM, 0x00));
			wr(DDM, 0x1c, 0xffffffff);
			wr(DDM, 0x00, 0xffffffff);
			wr(DDM, 0x2c, 0);
			if (opt_axi >= 0)
				rst[1] = 1;
			*ms = now_ms() - t0;
			return -3;
		}
	}
	crumb(8, "polling DDM");
	do {
		ddm = rr(DDM, 0x00);
		t = now_ms();
	} while (!ddm && t - t0 < 500);
	*ms = t - t0;
	if (verbose || !ddm) {
		fprintf(stderr, "  DDM status %08x after %.2f ms\n", ddm, *ms);
		usleep(30000);
	}
	if (opt_exp)
		*ms = hw_ms;
	if (!ddm && opt_exp)
		return -3;
	crumb(9, "reading MP4 status");
	mp4 = rr(MP4, 0x00);
	vld = 0;
	if (ddm == 0x40 || (opt_exp && !opt_vldstat)) {
		vld_stuck = 1;
	} else {
		crumb(10, "reading VLD status");
		vld = rr(VLD, 0x100);
	}
	crumb(11, "reading IMC status");
	imc = rr(IMC, 0x00);
	crumb(12, "reading MI status");
	mi = rr(MI, 0x00);
	crumb(13, "acknowledging");
	if (ddm & 0x200)
		wr(DDM, 0x00, 0x200);
	ack_all(vld_stuck);
	if (!opt_exp || opt_vldstat)
		vld_stuck = 0;
	hw_sleep();
	crumb(14, "picture finished");
	i = (mp4 & 4) && !(mp4 & ~4u) && !(vld & ~0x20u) && !(imc & ~2u) &&
	    ddm != 0x40 && !(mi & 0x40);
	if (verbose || !i)
		printf("  %c-VOP quant %d hdr %u bits (%u in the word) len %u: DDM %08x MP4 %08x VLD %08x IMC %08x MI %08x, %.2f ms%s\n",
		       "IPBS"[p->type], p->quant, hbits, hbits & 31,
		       len, ddm, mp4, vld, imc, mi, *ms, i ? "" : "  <-- not clean");
	return i ? 0 : -1;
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
	d = calloc(1, *len + 16);
	if (fread(d, 1, *len, f) != *len)
		exit(1);
	fclose(f);
	return d;
}

static int cmd_dec(const char *in, const char *out, int maxpics)
{
	u32 len, i, start = 0;
	u8 *d = load(in, &len);
	struct vol v = { 0 };
	struct vop p;
	FILE *fo = fopen(out, "wb");
	int h263 = len > 3 && !d[0] && !d[1] && (d[2] & 0xfc) == 0x80;
	int npics = 0, bad = 0, cur = 0, have = 0, kind = 0;
	double total = 0, ms;

	if (!fo) {
		perror(out);
		return 1;
	}
	crumb_init();

	/* units: from one start code to the next */
	for (i = 0; i <= len; i++) {
		int sc = 0, next = 0;

		if (i + 3 <= len && !d[i] && !d[i + 1]) {
			if (h263 && (d[i + 2] & 0xfc) == 0x80)
				sc = 1;
			else if (!h263 && d[i + 2] == 1 && i + 4 <= len)
				sc = 1, next = d[i + 3];
		}
		if (!sc && i < len)
			continue;
		if (have) {
			struct rd r = { .p = d + start, .nbits = (i - start) * 8 };
			u32 ulen = i - start;

			if (!h263 && kind >= 0x20 && kind <= 0x2f) {
				r.pos = 32;
				if (parse_vol(&r, &v))
					fprintf(stderr, "VOL not usable (shape, sprites, scalability...)\n");
			} else if (h263 || kind == 0xb6) {
				int ok = h263 ? !parse_h263(&r, &v, &p) :
						v.valid && !parse_vop(&r, &v, &p);

				if (ok && !mbw) {
					mbw = (v.width + 15) / 16;
					mbh = (v.height + 15) / 16;
					luma_sz = mbw * mbh * 256;
					pic_sz = 2 * ((luma_sz + 0xfff) & ~0xfffu);
					printf("%dx%d (%ux%u MBs) %s, vti bits %d, quant_type %d, qpel %d, resync %d, dp %d, rvlc %d, interlaced %d\n",
					       v.width, v.height, mbw, mbh,
					       v.short_header ? "H.263" : "MPEG-4",
					       v.vti_bits, v.quant_type, v.quarter_sample,
					       !v.resync_disable, v.data_partitioned,
					       v.rvlc, v.interlaced);
					memset(mem + M_PICS, 0x80, 4 * pic_sz);
				}
				if (ok && p.coded) {
					int o = !cur;

					while (ulen && !d[start + ulen - 1])
						ulen--;
					int rc = decode(&v, &p, d + start, ulen,
							(opt_refout && !npics) ? o : cur, o, &ms);

					if (rc == -3) {
						fprintf(stderr, "stopping\n");
						fclose(fo);
						return 1;
					}
					if (rc == -2)
						ok = 0;
					else if (rc)
						bad++;
					if (ok) {
						total += ms;
						cur = o;
					}
				}
				if (ok) {
					fwrite(mem + pic_luma(cur), 1, luma_sz, fo);
					fwrite(mem + pic_chroma(cur), 1, luma_sz / 2, fo);
					npics++;
				}
			}
		}
		start = i;
		kind = next;
		have = 1;
		if (maxpics && npics >= maxpics)
			break;
	}
	crumb(0, "done");
	fclose(fo);
	printf("%d pictures, %d not clean, %.2f ms per picture\n", npics, bad,
	       npics ? total / npics : 0);
	return 0;
}

/* ---- the same decode through the kernel driver ---- */

static int opt_lead;		/* zero bytes in front of every buffer */
static int opt_split;		/* headers in a buffer of their own */

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

#define DIE(what) do { perror(what); exit(1); } while (0)
#define NCAP 3

static int cmd_v4l2(const char *in, const char *out, int maxpics)
{
	u32 len, i, start = 0, au = 0;
	u8 *d = load(in, &len), *omap = NULL, *cmap[NCAP];
	struct vol v = { 0 };
	struct vop p;
	FILE *fo = fopen(out, "wb");
	int h263 = len > 3 && !d[0] && !d[1] && (d[2] & 0xfc) == 0x80;
	int fd = -1, npics = 0, errs = 0, queued = 0, have = 0, kind = 0, type, setup = 0;
	struct v4l2_pix_format cf = { 0 };
	struct v4l2_requestbuffers rb;
	struct v4l2_buffer b;
	struct v4l2_decoder_cmd cmd = { .cmd = V4L2_DEC_CMD_STOP };
	double total = 0, t0;
	char path[32];

	if (!fo)
		DIE(out);
	for (i = 0; i < 8 && fd < 0; i++) {
		struct v4l2_capability c;

		snprintf(path, sizeof(path), "/dev/video%d", (int)i);
		fd = open(path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		if (xioctl(fd, VIDIOC_QUERYCAP, &c) || strcmp((char *)c.driver, "s5l8720-mpvd")) {
			close(fd);
			fd = -1;
		}
	}
	if (fd < 0) {
		fprintf(stderr, "no s5l8720-mpvd video device\n");
		return 1;
	}

	/* units from one start code to the next; a buffer is the units up to
	 * and including a picture */
	for (i = 0; i <= len; i++) {
		int sc = 0, next = 0, pic;

		if (i + 3 <= len && !d[i] && !d[i + 1]) {
			if (h263 && (d[i + 2] & 0xfc) == 0x80)
				sc = 1;
			else if (!h263 && d[i + 2] == 1 && i + 4 <= len)
				sc = 1, next = d[i + 3];
		}
		if (!sc && i < len)
			continue;
		pic = have && (h263 || kind == 0xb6);
		if (have && !setup && (pic || (kind >= 0x20 && kind <= 0x2f))) {
			struct rd r = { .p = d + start, .nbits = (i - start) * 8 };

			if (h263)
				parse_h263(&r, &v, &p);
			else if (kind != 0xb6) {
				r.pos = 32;
				parse_vol(&r, &v);
			}
		}
		if (pic && !setup) {
			struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
			u32 k;

			mbw = (v.width + 15) / 16;
			mbh = (v.height + 15) / 16;
			luma_sz = mbw * mbh * 256;
			f.fmt.pix.pixelformat = h263 ? V4L2_PIX_FMT_H263 : V4L2_PIX_FMT_MPEG4;
			f.fmt.pix.width = v.width;
			f.fmt.pix.height = v.height;
			f.fmt.pix.sizeimage = 512 * 1024;
			if (xioctl(fd, VIDIOC_S_FMT, &f))
				DIE("S_FMT");
			f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			if (xioctl(fd, VIDIOC_G_FMT, &f))
				DIE("G_FMT");
			cf = f.fmt.pix;
			printf("%dx%d %s; capture %.4s %ux%u stride %u size %u\n", v.width,
			       v.height, h263 ? "H.263" : "MPEG-4", (char *)&cf.pixelformat,
			       cf.width, cf.height, cf.bytesperline, cf.sizeimage);
			memset(&rb, 0, sizeof(rb));
			rb.memory = V4L2_MEMORY_MMAP;
			rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			rb.count = 1;
			if (xioctl(fd, VIDIOC_REQBUFS, &rb))
				DIE("REQBUFS out");
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			b.memory = V4L2_MEMORY_MMAP;
			if (xioctl(fd, VIDIOC_QUERYBUF, &b))
				DIE("QUERYBUF out");
			omap = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
			rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			rb.count = NCAP;
			if (xioctl(fd, VIDIOC_REQBUFS, &rb) || rb.count != NCAP)
				DIE("REQBUFS cap");
			for (k = 0; k < NCAP; k++) {
				memset(&b, 0, sizeof(b));
				b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
				b.memory = V4L2_MEMORY_MMAP;
				b.index = k;
				if (xioctl(fd, VIDIOC_QUERYBUF, &b))
					DIE("QUERYBUF cap");
				cmap[k] = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED,
					       fd, b.m.offset);
				if (omap == MAP_FAILED || cmap[k] == MAP_FAILED)
					DIE("mmap");
				memset(cmap[k], 0x80, b.length);
				if (xioctl(fd, VIDIOC_QBUF, &b))
					DIE("QBUF cap");
			}
			type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			if (xioctl(fd, VIDIOC_STREAMON, &type))
				DIE("STREAMON out");
			type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			if (xioctl(fd, VIDIOC_STREAMON, &type))
				DIE("STREAMON cap");
			setup = 1;
		}
		/* send [au, i) when it ends with a picture, or, with -split,
		 * the headers before a picture on their own */
		if (setup && (pic || (opt_split && have && next == 0xb6 && start + 0 >= au && i > au))) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			u32 n = i - au;

			memset(omap, 0, opt_lead);
			memcpy(omap + opt_lead, d + au, n);
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			b.memory = V4L2_MEMORY_MMAP;
			b.bytesused = n + opt_lead;
			b.timestamp.tv_usec = ++queued;
			t0 = now_ms();
			if (xioctl(fd, VIDIOC_QBUF, &b))
				DIE("QBUF out");
			if (poll(&pfd, 1, 2000) != 1) {
				fprintf(stderr, "buffer %d did not come back\n", queued);
				break;
			}
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			b.memory = V4L2_MEMORY_MMAP;
			if (xioctl(fd, VIDIOC_DQBUF, &b))
				DIE("DQBUF out");
			if (pic)
				total += now_ms() - t0;
			if (b.flags & V4L2_BUF_FLAG_ERROR) {
				errs++;
				if (verbose)
					printf("buffer %d (%u bytes): error\n", queued, n);
			}
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			b.memory = V4L2_MEMORY_MMAP;
			if (!xioctl(fd, VIDIOC_DQBUF, &b)) {
				fwrite(cmap[b.index], 1, luma_sz, fo);
				fwrite(cmap[b.index] + cf.bytesperline * cf.height, 1, luma_sz / 2, fo);
				npics++;
				if (verbose)
					printf("picture %d: buffer %u, sequence %u%s\n", npics,
					       b.index, b.sequence,
					       (b.flags & V4L2_BUF_FLAG_ERROR) ? ", ERROR" : "");
				/* straight back: the driver must keep its reference safe */
				if (xioctl(fd, VIDIOC_QBUF, &b))
					DIE("QBUF cap");
			}
			au = i;
		}
		start = i;
		kind = next;
		have = 1;
		if (maxpics && npics >= maxpics)
			break;
	}
	if (setup) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		if (xioctl(fd, VIDIOC_DECODER_CMD, &cmd))
			perror("DECODER_CMD stop");
		if (poll(&pfd, 1, 500) == 1) {
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			b.memory = V4L2_MEMORY_MMAP;
			if (!xioctl(fd, VIDIOC_DQBUF, &b))
				printf("end of stream: buffer %u, %u bytes, last flag %s\n", b.index,
				       b.bytesused, (b.flags & V4L2_BUF_FLAG_LAST) ? "set" : "NOT set");
		} else {
			printf("end of stream: no last buffer\n");
		}
		type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		xioctl(fd, VIDIOC_STREAMOFF, &type);
		type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		xioctl(fd, VIDIOC_STREAMOFF, &type);
	}
	fclose(fo);
	printf("%d pictures, %d buffers in error, %.2f ms per picture (queue to done)\n",
	       npics, errs, npics ? total / npics : 0);
	return 0;
}

static int cmd_probe(void)
{
	static const struct { int u; const char *name; u32 from, to; } rng[] = {
		{ DDM, "DDM", 0x00, 0x2c }, { MP4, "MP4", 0x00, 0x3c },
		{ MP4, "MP4", 0x60, 0x6c }, { MP4, "MP4", 0x9c, 0xac },
		{ VLD, "VLD", 0x100, 0x110 }, { IMC, "IMC", 0x00, 0x14 },
		{ MI, "MI", 0x00, 0x80 }, { IQ, "IQ", 0x1200, 0x120c },
		{ IQ, "IQ", 0x1800, 0x1804 } };
	unsigned int i;
	u32 o;

	printf("wake-up: %s, DDM+0x2c = %08x\n", hw_wake() ? "FAILED" : "ok", rr(DDM, 0x2c));
	for (i = 0; i < sizeof(rng) / sizeof(rng[0]); i++) {
		printf("%s %03x:", rng[i].name, rng[i].from);
		for (o = rng[i].from; o <= rng[i].to; o += 4)
			printf(" %08x", rr(rng[i].u, o));
		printf("\n");
	}
	wr(IQ, 0x1200, 0x1a5);
	wr(IQ, 0x1300, 0xffffffff);
	printf("IQ write test: 0x1200 = %08x, 0x1300 = %08x\n", rr(IQ, 0x1200), rr(IQ, 0x1300));
	hw_sleep();
	return 0;
}

int main(int argc, char **argv)
{
	while (argc > 1 && argv[1][0] == '-') {
		if (!strcmp(argv[1], "-v"))
			verbose++;
		else if (!strncmp(argv[1], "-skip=", 6))
			opt_skip = atoi(argv[1] + 6);
		else if (!strncmp(argv[1], "-pmu=", 5))
			opt_pmu = strtol(argv[1] + 5, NULL, 0);
		else if (!strncmp(argv[1], "-axi=", 5))
			opt_axi = atoi(argv[1] + 5);
		else if (!strncmp(argv[1], "-rst8=", 6))
			opt_rst8 = strtol(argv[1] + 6, NULL, 0);
		else if (!strncmp(argv[1], "-wc=", 4))
			sscanf(argv[1] + 4, "%d,%d", &opt_wc[0], &opt_wc[1]);
		else if (!strcmp(argv[1], "-packed"))
			opt_packed = 1;
		else if (!strcmp(argv[1], "-refout"))
			opt_refout = 1;
		else if (!strncmp(argv[1], "-rlead=", 7))
			opt_rlead = atoi(argv[1] + 7);
		else if (!strcmp(argv[1], "-fast"))
			opt_fast = 1;
		else if (!strncmp(argv[1], "-w1=", 4))
			opt_wait[1] = atoi(argv[1] + 4);
		else if (!strncmp(argv[1], "-w2=", 4))
			opt_wait[2] = atoi(argv[1] + 4);
		else if (!strncmp(argv[1], "-w3=", 4))
			opt_wait[3] = atoi(argv[1] + 4);
		else if (!strncmp(argv[1], "-lead=", 6))
			opt_lead = atoi(argv[1] + 6);
		else if (!strcmp(argv[1], "-split"))
			opt_split = 1;
		else if (!strncmp(argv[1], "-ctl=", 5))
			opt_ctl = strtoul(argv[1] + 5, NULL, 0);
		else if (!strcmp(argv[1], "-vldstat"))
			opt_vldstat = 1;
		else if (!strcmp(argv[1], "-exp"))
			opt_exp = 1;
		else if (!strncmp(argv[1], "-i2c=", 5))
			opt_i2c = atoi(argv[1] + 5);
		else if (!strcmp(argv[1], "-matrix"))
			opt_matrix = 1;
		argv++;
		argc--;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: n72mpvd [-v] [-skip=0|1|2|3] [-matrix] [-i2c=N] probe | dec FILE OUT [pictures]\n");
		return 1;
	}
	if (!strcmp(argv[1], "v4l2") && argc > 3)
		return cmd_v4l2(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
	map_all();
	if (!strcmp(argv[1], "probe"))
		return cmd_probe();
	if (!strcmp(argv[1], "dec") && argc > 3)
		return cmd_dec(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
	return 1;
}
