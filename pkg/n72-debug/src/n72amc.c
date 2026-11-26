/* SPDX-License-Identifier: MIT */
/*
 * n72amc: raw /dev/mem bring-up of the S5L8720 AMC (audio coprocessor at
 * 0x38500000, SRAM 0x22000000) on the iPod touch 2G. Prototype for the
 * s5l8720-amc kernel driver; spec in n72-ramboot/audio/AMC-HW.md. Do not
 * run it while the kernel driver is bound.
 *
 *   n72amc id                         ungate, set the DE clock, read UID/config
 *   n72amc regs                       self tests 4-9 (register read-back)
 *   n72amc fifo                       self tests 1-2 (Stream In FIFO loopback)
 *   n72amc detest FW                  self test 10 (FW = amc-test-de.bin)
 *   n72amc bsutest FW                 self test 12 (FW = amc-test-bsu.bin)
 *   n72amc boot FW                    configure a codec up to the header check
 *   n72amc dec FW IN OUT [RATE] [N]   PIO decode: IN = raw packets back to back
 *                                     (AAC access units / MP3 frames), OUT =
 *                                     S16_LE interleaved; N = packets (default all)
 *   n72amc off                        gate the block again
 *
 * Build: n72-alpine/build.sh (static, Alpine armhf).
 */
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static volatile uint32_t *amc, *clk;
static volatile uint8_t *sram;

#define R(o) amc[(o) / 4]
#define W(o, v) (amc[(o) / 4] = (v))
#define SR16(o) (*(volatile uint16_t *)(sram + (o)))
#define SR32(o) (*(volatile uint32_t *)(sram + (o)))

static void say(const char *f, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *f, ...)
{
	va_list ap;
	va_start(ap, f); vfprintf(stderr, f, ap); va_end(ap);
	fflush(stderr);
}

static void *map(off_t pa, size_t len)
{
	static int fd = -1;
	if (fd < 0 && (fd = open("/dev/mem", O_RDWR | O_SYNC)) < 0) { perror("/dev/mem"); exit(1); }
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	return p;
}

static double now(void)
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void gate(int on)
{
	if (on) {
		clk[0x48 / 4] &= ~0x18u;
		clk[0x4c / 4] &= ~0x20000u;
	} else {
		clk[0x4c / 4] |= 0x20000u;
		clk[0x48 / 4] |= 0x18u;
	}
}

static void up(void)
{
	clk = map(0x3c500000, 0x1000);
	say("clk 0x48=%08x 0x4c=%08x div=%x\n", clk[0x48 / 4], clk[0x4c / 4], clk[0] & 0xf);
	gate(1);
	say("ungated: 0x48=%08x 0x4c=%08x\n", clk[0x48 / 4], clk[0x4c / 4]);
	amc = map(0x38500000, 0x2000);
	W(0x1000, 3);	/* 133 MHz / 4 = 33 MHz, at most 34 MHz */
	say("div reg=%x\n", R(0x1000));
	sram = map(0x22000000, 0x30000);
}

static int fails;
static void check(int ok, const char *what, uint32_t got)
{
	say("  %-40s %s (%08x)\n", what, ok ? "ok" : "FAIL", got);
	if (!ok) fails++;
}

/* DMA channel command: 4 halt, wait for 7, then cmd (0x10 / 0x70) */
static int dma_cmd(unsigned b, unsigned cmd)
{
	int i;
	W(b + 0x10, 4);
	for (i = 0; i < 10 && (R(b + 0x14) & 7) != 7; i++);
	if ((R(b + 0x14) & 7) != 7) { say("ch %03x: no halt (status %x)\n", b, R(b + 0x14)); return -1; }
	W(b + 0x10, 0x10);
	if (cmd == 0x70) W(b + 0x10, 0x60);
	return 0;
}

static void quiesce(void)
{
	int i;
	W(0xa90, 0x07ffffff); W(0xb10, 0xffffffff);
	dma_cmd(0x100, 0x70);
	for (i = 0; i < 20 && (R(0x160) & 0xf); i++) (void)R(0x15c);
	dma_cmd(0x180, 0x70);
	for (i = 0; i < 20 && R(0x1e0); i++) (void)R(0x1dc);
	dma_cmd(0x000, 0x70);
	W(0x99c, 3);
}

static void cmd_id(void)
{
	say("UID 0xc80 = %08x (expect 004e7309)\n", R(0xc80));
	say("mem cfg 0xa44=%08x 0xa58=%08x 0xa6c=%08x\n", R(0xa44), R(0xa58), R(0xa6c));
	say("status 0xa98=%08x 0xb18=%08x en 0xa94=%08x\n", R(0xa98), R(0xb18), R(0xa94));
	for (unsigned b = 0; b < 0x280; b += 0x20)
		if (b < 0x80 || b == 0x100 || b == 0x180 || b == 0x200)
			say("ch %03x: lli %08x ctl %08x st %x\n", b, R(b), R(b + 4), R(b + 0x14));
	say("fifo in %x out %x\n", R(0x160), R(0x1e0));
}

static void cmd_regs(void)
{
	uint32_t v;
	int i;
	W(0x988, 0x100); v = R(0x988); check(v == 0x100, "start address 0x100", v);
	W(0x988, 0xf00); v = R(0x988); check(v == 0xf00, "start address 0xf00", v);
	W(0x994, 1); v = R(0x998) & 1; check(v == 0, "start status clear", v);
	W(0x990, 1); v = R(0x998) & 1; check(v == 1, "start status set", v);
	W(0x994, 1); v = R(0x998) & 1; check(v == 0, "start status clear again", v);
	W(0xa90, 0x7ffffff); W(0xb10, ~0u);
	check(R(0xa94) == 0 && R(0xb14) == 0, "irq masks clear", R(0xa94) | R(0xb14));
	for (i = 0, v = 0; i < 27; i++) {
		W(0xa8c, 1u << i);
		if (R(0xa94) != 1u << i) v++;
		W(0xa90, 1u << i);
		if (R(0xa94)) v++;
	}
	check(v == 0, "irq group 0 walk", v);
	for (i = 0, v = 0; i < 32; i++) {
		W(0xb0c, 1u << i);
		if (R(0xb14) != 1u << i) v++;
		W(0xb10, 1u << i);
		if (R(0xb14)) v++;
	}
	check(v == 0, "irq group 1 walk", v);
	for (i = 0, v = 0; i < 3; i++) {
		unsigned b = 0x800 + 0x10 * i;
		W(b + 4, 1); if (R(b + 8) & 1) v++;
		W(b, 1); if (!(R(b + 8) & 1)) v++;
		W(b + 4, 1); if (R(b + 8) & 1) v++;
	}
	check(v == 0, "mailboxes 0-2", v);
	W(0x844, 1); v = R(0x84c) & 1; check(v != 0, "semaphore take", v);
	W(0x848, 1); v = R(0x84c) & 1; check(v == 0, "semaphore release", v);
	W(0xc28, 0xf); W(0xc38, 0x7ffffff);
	check(R(0xc2c) == 0 && R(0xc3c) == 0, "stall sources clear", R(0xc2c) | R(0xc3c));
	for (i = 0, v = 0; i < 4; i++) {
		W(0xc24, 1u << i); if (R(0xc2c) != 1u << i) v++;
		W(0xc28, 1u << i); if (R(0xc2c)) v++;
	}
	for (i = 0; i < 27; i++) {
		W(0xc34, 1u << i); if (R(0xc3c) != 1u << i) v++;
		W(0xc38, 1u << i); if (R(0xc3c)) v++;
	}
	check(v == 0, "stall source walk", v);
	for (i = 0; i < 18; i++) {
		uint32_t e = 1u << 31 | 1u << 30 | (uint32_t)(i + 1) << 9 | i;
		W(0x938 + 4 * i, e);
		if (R(0x938 + 4 * i) != e) { check(0, "mmu entry", R(0x938 + 4 * i)); break; }
		W(0x938 + 4 * i, 0);
	}
	say("%d failures\n", fails);
}

static void cmd_fifo(void)
{
	int i, n;
	uint32_t v;
	quiesce();
	W(0x118, 1);
	check((R(0x160) & 0xf) == 0, "stream in fifo empty", R(0x160));
	W(0x150, 0xf);
	for (i = n = 0; i < 8 && (R(0x160) & 0xf) < 8; i++, n++) W(0x154, (2u * i) << 16 | (2 * i + 1));
	check(n == 8 && (R(0x160) & 0xf) == 8, "8 words in, level 8", R(0x160));
	for (i = 0, v = 0; i < 8; i++) if (R(0x15c) != ((2u * i) << 16 | (2 * i + 1))) v++;
	check(v == 0 && (R(0x160) & 0xf) == 0, "read back, empty", v);
	W(0x154, 0xbacdef56); v = R(0x15c); check(v == 0xbacdef56, "word loopback", v);
	say("%d failures\n", fails);
}

/* firmware file (n72-alpine/tools/amc-fw-from-kext.py) */
struct fw { uint32_t type, mmu[18]; uint8_t *sec[2]; size_t len; uint8_t *buf; };

static void fw_read(struct fw *f, const char *path)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) { perror(path); exit(1); }
	f->buf = malloc(1 << 20);
	f->len = fread(f->buf, 1, 1 << 20, fp);
	fclose(fp);
	uint32_t *h = (uint32_t *)f->buf;
	if (memcmp(f->buf, "AMCF", 4) || h[1] != 1 || h[3] != 18) { say("%s: bad firmware\n", path); exit(1); }
	f->type = h[2];
	memcpy(f->mmu, h + 4, sizeof f->mmu);
	uint8_t *p = f->buf + 4 * 22;
	for (int s = 0; s < 2; s++) {
		f->sec[s] = p;
		uint32_t n = *(uint32_t *)p; p += 4;
		while (n--) { uint32_t l = ((uint32_t *)p)[1]; p += 8 + ((l + 3) & ~3u); }
	}
}

static void fw_load(struct fw *f, int s)
{
	uint8_t *p = f->sec[s];
	uint32_t n = *(uint32_t *)p, bytes = 0; p += 4;
	while (n--) {
		uint32_t o = ((uint32_t *)p)[0], l = ((uint32_t *)p)[1];
		/* 16-bit cells: copy halfwords (the window may not take byte writes) */
		for (uint32_t i = 0; i + 1 < l; i += 2) SR16(o + i) = p[8 + i] | p[9 + i] << 8;
		p += 8 + ((l + 3) & ~3u);
		bytes += l;
	}
	say("section %d: %u bytes\n", s, bytes);
}

static int wait_bit2(double tmo)
{
	double t0 = now();
	while (!(R(0xa98) & 4)) {
		if (now() - t0 > tmo) { say("timeout: 0xa98=%08x\n", R(0xa98)); return -1; }
	}
	return 0;
}

static int boot(struct fw *f)
{
	int i;
	quiesce();
	for (i = 0; i < 18; i++) W(0x938 + 4 * i, f->mmu[i]);
	fw_load(f, 0);
	W(0x984, 0);
	if (wait_bit2(1.0)) return -1;
	W(0xc48, 4);
	say("boot stub done, 0xa98=%08x\n", R(0xa98));
	return 0;
}

static void cmd_test(const char *path, int bsu)
{
	struct fw f;
	int i;
	fw_read(&f, path);
	quiesce();
	W(0xc48, 4);
	if (boot(&f)) return;
	if (bsu) W(0x118, 1);
	SR32(0x28000) = 0;
	fw_load(&f, 1);
	W(0x984, 0);
	if (bsu) {
		static const uint32_t in[4] = { 0x5a5a1234, 0x56789abc, 0xdef0a5a5, 0xcccc3333 };
		W(0x150, 0xf);
		for (i = 0; i < 4; i++) W(0x154, in[i]);
	}
	if (wait_bit2(1.0)) return;
	W(0xc48, 4);
	if (bsu) {
		static const uint32_t exp[8] = { 0x5a5a, 0x1234, 0x5678, 0x9abc, 0xdef0, 0xa5a5, 0xcccc, 0x3333 };
		for (i = 0; i < 8; i++) say("  [%d] %06x (expect %04x)\n", i, SR32(0x20000 + 4 * i) & 0xffffff, exp[i]);
		return;
	}
	int bad = 0, alt = 0;
	for (i = 0; i < 256; i++) {
		if ((SR32(0x20000 + 4 * i) & 0xffffff) != (uint32_t)i) bad++;
		if ((SR32(0x10000 + 4 * i) & 0xffffff) != (uint32_t)i) alt++;
	}
	say("ramp at 0x22020000: %d mismatches; at 0x22010000: %d\n", bad, alt);
	for (i = 0; i < 8; i++) say("  %08x %08x\n", SR32(0x20000 + 4 * i), SR32(0x10000 + 4 * i));
}

static const unsigned pcm_size[] = { 0x1200, 0x1000, 0x2000, 0x4000, 0x140, 0x1000 };

static int configure(struct fw *f, unsigned rate)
{
	if (boot(f)) return -1;
	fw_load(f, 1);
	W(0x988, 0);
	unsigned nb = SR16(0x28002), len = SR16(0x28004), want = f->type == 3 ? 1 : 2;
	say("header: buffers %u, length %u samples (expect %u, %u)\n", nb, len, want, pcm_size[f->type] / 2);
	if (nb != want || len * 2 != pcm_size[f->type]) return -1;
	static const unsigned rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };
	unsigned sri = 4;
	for (unsigned i = 0; i < 12; i++) if (rates[i] == rate) sri = i;
	SR16(0x2ff00) = 0;
	SR16(0x2ff00) |= 1;
	switch (f->type) {
	case 0: SR16(0x2ff00) = 1; break;
	case 1: SR16(0x2ff04) = 0; SR16(0x2ff06) = sri; SR16(0x2ff00) = 7; break;
	case 2: SR16(0x2ff04) = (rate / 2) >> 16; SR16(0x2ff06) = (rate / 2) & 0xffff;
		SR16(0x2ff08) = 0; SR16(0x2ff0a) = 0; SR16(0x2ff00) = 0x1f; break;
	}
	return 0;
}

static void cmd_dec(const char *fwp, const char *inp, const char *outp, unsigned rate, long npk)
{
	struct fw f;
	fw_read(&f, fwp);
	FILE *fi = fopen(inp, "rb"), *fo = fopen(outp, "wb");
	if (!fi || !fo) { perror("open"); exit(1); }
	static uint8_t in[1 << 23];
	size_t inlen = fread(in, 1, sizeof in - 64, fi), pos = 0;
	memset(in + inlen, 0, 64);
	if (configure(&f, rate)) { say("configure failed\n"); return; }
	SR32(0x2ff28) = 0; SR32(0x2ff2c) = 0;
	say("after configure: a98=%08x\n", R(0xa98));
	W(0x804, 1); W(0x858, 1);
	say("after 804/858: a98=%08x\n", R(0xa98));
	W(0x118, 1);	/* host feeds the Stream In FIFO */
	W(0x150, 0xf);
	unsigned size = pcm_size[f.type];
	static uint16_t pcm[0x2000];
	long k;
	double t0 = now(), busy = 0;
	for (k = 0; npk < 0 || k < npk; k++) {
		SR16(0x2800a) = 0; SR16(0x2800e) = 0;
		double t1 = now();
		W(0x98c, 1);
		while (!(R(0xa98) & 0x1004)) {
			if ((R(0x160) & 0xf) < 8 && pos < inlen + 32) {
				W(0x154, (uint32_t)in[pos] << 24 | in[pos + 1] << 16 | in[pos + 2] << 8 | in[pos + 3]);
				pos += 4;
			} else if (now() - t1 > 0.5) {
				say("packet %ld: timeout, 0xa98=%08x in pos %zu/%zu\n", k, R(0xa98), pos, inlen);
				goto out;
			}
		}
		busy += now() - t1;
		uint32_t st = R(0xa98);
		if (st & 0x1000) {
			say("packet %ld: DE error, S=%04x code %u, 0xa98=%08x\n", k, SR16(0x2ff28), SR16(0x2ff2a), st);
			W(0x804, 1); W(0x858, 1);
			goto out;
		}
		W(0xc48, 4);
		unsigned f0 = SR16(0x2800a), f1 = SR16(0x2800e), b = f0 ? 0 : 1;
		if (k < 3) say("packet %ld: flags %x %x, hdr %04x %04x %04x %04x, in %zu\n", k, f0, f1,
			       SR16(0x28000), SR16(0x28006), SR16(0x28008), SR16(0x2800c), pos);
		if (!f0 && !f1) { say("packet %ld: no buffer flagged\n", k); }
		for (unsigned i = 0; i < size / 2; i++) pcm[i] = SR16(0x28100 + b * size + 2 * i);
		fwrite(pcm, 1, size, fo);
		if (pos >= inlen + 32) { k++; break; }
	}
out:
	say("%ld packets in %.3f s (DE busy %.3f s), input %zu of %zu bytes\n", k, now() - t0, busy, pos, inlen);
	fclose(fo);
}

int main(int argc, char **argv)
{
	if (argc < 2) { say("usage: see the source\n"); return 2; }
	up();
	const char *c = argv[1];
	if (!strcmp(c, "id")) cmd_id();
	else if (!strcmp(c, "regs")) cmd_regs();
	else if (!strcmp(c, "fifo")) cmd_fifo();
	else if (!strcmp(c, "detest") && argc > 2) cmd_test(argv[2], 0);
	else if (!strcmp(c, "bsutest") && argc > 2) cmd_test(argv[2], 1);
	else if (!strcmp(c, "boot") && argc > 2) { struct fw f; fw_read(&f, argv[2]); configure(&f, 44100); }
	else if (!strcmp(c, "dec") && argc > 4)
		cmd_dec(argv[2], argv[3], argv[4], argc > 5 ? atoi(argv[5]) : 44100, argc > 6 ? atol(argv[6]) : -1);
	else if (!strcmp(c, "mb")) {
		static const unsigned o[] = { 0x808, 0x818, 0x828, 0x838, 0x84c, 0x85c, 0x860, 0x8f0, 0xa98, 0xa9c, 0xb18, 0xb1c, 0x998, 0xc2c, 0xc3c, 0xc4c };
		for (unsigned i = 0; i < sizeof o / sizeof *o; i++) say("%03x=%08x ", o[i], R(o[i]));
		say("\n");
		for (int i = 0; i < 8; i++) say("hdr+%x=%04x ", 2 * i, SR16(0x28000 + 2 * i));
		say("\nS %04x %04x %04x P %04x %04x %04x %04x\n", SR16(0x2ff28), SR16(0x2ff2a), SR16(0x2ff2c), SR16(0x2ff00), SR16(0x2ff02), SR16(0x2ff04), SR16(0x2ff06));
		if (argc > 3) { W(strtoul(argv[2], 0, 16), strtoul(argv[3], 0, 16)); say("wrote; a98=%08x\n", R(0xa98)); }
	}
	else if (!strcmp(c, "off")) { quiesce(); gate(0); }
	else { say("unknown command\n"); return 2; }
	return fails ? 1 : 0;
}
