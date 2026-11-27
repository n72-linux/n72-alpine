/* SPDX-License-Identifier: MIT */
/*
 * n72amcmix: an AAC decode and an encode through two /dev/amc contexts,
 * alternating every D packets / E blocks. Since the driver's arbitration
 * (the DE cannot do both in real time) the decoder gets EBUSY once the
 * encoder is started: this shows that. To exercise the save/restore of a
 * switch, run two decoders at once instead (two `n72amcdec -b 1` on the
 * same file: both outputs equal the single run's).
 *
 *   n72amcmix [-d D] [-e E] [-b bitrate] IN.aac IN.wav OUT.pcm OUT.aac
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/s5l8720-amc.h>

static double now(void)
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint8_t *slurp(const char *p, long *len)
{
	FILE *f = fopen(p, "rb");
	if (!f) { perror(p); exit(1); }
	fseek(f, 0, SEEK_END); *len = ftell(f); rewind(f);
	uint8_t *d = malloc(*len + 16);
	if (fread(d, 1, *len, f) != (size_t)*len) { perror(p); exit(1); }
	fclose(f);
	return d;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int main(int argc, char **argv)
{
	unsigned D = 8, E = 4, bitrate = 256000;
	int o;
	while ((o = getopt(argc, argv, "d:e:b:")) != -1) {
		if (o == 'd') D = atoi(optarg);
		else if (o == 'e') E = atoi(optarg);
		else if (o == 'b') bitrate = atoi(optarg);
		else return 2;
	}
	if (argc - optind != 4 || !D || D > 64 || !E || E > AMC_MAX_ENC_BLOCKS) {
		fprintf(stderr, "usage: n72amcmix [-d D] [-e E] [-b bitrate] IN.aac IN.wav OUT.pcm OUT.aac\n");
		return 2;
	}
	long alen, wlen;
	uint8_t *aac = slurp(argv[optind], &alen), *wav = slurp(argv[optind + 1], &wlen);
	FILE *fp = fopen(argv[optind + 2], "wb"), *fa = fopen(argv[optind + 3], "wb");
	if (!fp || !fa) { perror("open"); return 1; }

	/* ADTS packets */
	static uint32_t off[65536], sz[65536];
	size_t np = 0;
	static const unsigned rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };
	unsigned arate = rates[(aac[2] >> 2) & 15], ach = (aac[2] & 1) << 2 | aac[3] >> 6;
	for (long i = 0; i + 7 <= alen && np < 65536; ) {
		unsigned fl = (aac[i + 3] & 3) << 11 | aac[i + 4] << 3 | aac[i + 5] >> 5, hl = (aac[i + 1] & 1) ? 7 : 9;
		if (aac[i] != 0xff || fl <= hl || (size_t)i + fl > (size_t)alen) break;
		off[np] = i + hl; sz[np] = fl - hl; np++; i += fl;
	}
	/* WAV */
	unsigned wrate = 0, wch = 0;
	const uint8_t *pcm = NULL; size_t pcmlen = 0;
	for (long i = 12; i + 8 <= wlen; ) {
		uint32_t cl = le32(wav + i + 4);
		if (!memcmp(wav + i, "fmt ", 4)) { wch = wav[i + 10]; wrate = le32(wav + i + 12); }
		if (!memcmp(wav + i, "data", 4)) { pcm = wav + i + 8; pcmlen = cl; break; }
		i += 8 + cl + (cl & 1);
	}
	if (!np || !pcm) { fprintf(stderr, "bad inputs\n"); return 1; }

	int fd = open("/dev/amc", O_RDWR), fe = open("/dev/amc", O_RDWR);
	if (fd < 0 || fe < 0) { perror("/dev/amc (two opens)"); return 1; }
	struct amc_start sd = { .codec = AMC_CODEC_AAC, .rate = arate, .channels = ach };
	struct amc_start se = { .codec = AMC_CODEC_AACENC, .rate = wrate, .channels = wch, .bitrate = bitrate };
	if (ioctl(fd, AMC_IOC_START, &sd) || ioctl(fe, AMC_IOC_START, &se)) { perror("AMC_IOC_START"); return 1; }

	size_t block = 1024 * wch * 2, nblocks = (pcmlen + block - 1) / block + 3, kd = 0, ke = 0;
	size_t frame = sd.frames_per_packet * ach * 2;
	uint8_t *dout = malloc(frame * D), *ein = calloc(E, block), *eout = malloc(E * AMC_MAX_AU), *dbuf = malloc(AMC_MAX_INPUT);
	uint32_t dsizes[64], esizes[AMC_MAX_ENC_BLOCKS];
	int sri = (aac[2] >> 2) & 15;
	unsigned sri_w = 4;
	for (unsigned i = 0; i < 12; i++) if (rates[i] == wrate) sri_w = i;
	double tdec = 0, tenc = 0, tdec_first = 0, tenc_first = 0;
	unsigned turns = 0;
	(void)sri;
	double t0 = now();
	while (kd < np || ke < nblocks) {
		turns++;
		for (int first = 1; kd < np && first >= 0; first--) {	/* D packets, in up to two calls */
			size_t n = 0, b = 0;
			while (kd + n < np && n < (first ? 1 : D - 1) && b + sz[kd + n] <= AMC_MAX_INPUT) {
				memcpy(dbuf + b, aac + off[kd + n], sz[kd + n]);
				dsizes[n] = sz[kd + n]; b += sz[kd + n]; n++;
			}
			if (!n) break;
			struct amc_decode d = { .in = (uintptr_t)dbuf, .sizes = (uintptr_t)dsizes, .out = (uintptr_t)dout,
						.npackets = n, .out_size = frame * D, .flags = kd + n == np ? AMC_DECODE_DRAIN : 0 };
			double t = now();
			if (ioctl(fd, AMC_IOC_DECODE, &d) || d.error) { fprintf(stderr, "decode failed at %zu: %d (%s)\n", kd, d.error, strerror(errno)); return 1; }
			t = now() - t;
			tdec += t;
			if (first) tdec_first += t;
			fwrite(dout, 1, d.out_bytes, fp);
			kd += d.packets_done;
		}
		for (int first = 1; ke < nblocks && first >= 0; first--) {	/* E blocks: one, then the rest */
			size_t n = nblocks - ke < (first ? 1u : E - 1) ? nblocks - ke : (first ? 1u : E - 1);
			if (!n) break;
			memset(ein, 0, n * block);
			size_t from = ke * block;
			if (from < pcmlen)
				memcpy(ein, pcm + from, pcmlen - from < n * block ? pcmlen - from : n * block);
			struct amc_encode e = { .in = (uintptr_t)ein, .out = (uintptr_t)eout, .sizes = (uintptr_t)esizes,
						.in_bytes = n * block, .out_size = n * AMC_MAX_AU };
			double t = now();
			if (ioctl(fe, AMC_IOC_ENCODE, &e) || e.error) { fprintf(stderr, "encode failed at %zu: %d\n", ke, e.error); return 1; }
			t = now() - t;
			tenc += t;
			if (first) tenc_first += t;
			uint8_t *p = eout;
			for (unsigned k = 0; k < e.packets; k++) {
				unsigned fl = esizes[k] + 7;
				uint8_t h[7] = { 0xff, 0xf1, (1 << 6) | (sri_w << 2) | (wch >> 2), (wch & 3) << 6 | (fl >> 11),
						 fl >> 3, (fl & 7) << 5 | 0x1f, 0xfc };
				fwrite(h, 1, 7, fa); fwrite(p, 1, esizes[k], fa); p += esizes[k];
			}
			ke += e.blocks_done;
		}
	}
	double t1 = now();
	fprintf(stderr, "%zu packets decoded, %zu blocks encoded, %u turns in %.2f s; decode %.2f s (first call of a turn %.1f ms avg), encode %.2f s (first call %.1f ms avg)\n",
		kd, ke, turns, t1 - t0, tdec, 1e3 * tdec_first / turns, tenc, 1e3 * tenc_first / turns);
	fclose(fp); fclose(fa);
	return 0;
}
