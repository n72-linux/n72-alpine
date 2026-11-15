/* SPDX-License-Identifier: MIT */
/*
 * n72amcdec: decode an ADTS AAC (.aac) or MP3 file on the AMC audio
 * coprocessor (/dev/amc, kernel driver s5l8720-amc) to raw PCM.
 *
 *   n72amcdec [-b packets-per-call] [-q] [-s N:SECONDS] IN.aac|IN.mp3 OUT.pcm|-
 *
 * -s N:SECONDS pauses after N packets (with the stream started), for
 * tests across a suspend or another stream taking the coprocessor.
 *
 * Output: S16_LE interleaved at the stream's rate (printed on stderr).
 * Prints the decode time and the CPU time it cost.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <linux/s5l8720-amc.h>

static const unsigned aac_rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
					22050, 16000, 12000, 11025, 8000, 7350 };

/* MP3 frame length; 0 if not a frame header */
static unsigned mp3_frame(const uint8_t *h, unsigned *rate, unsigned *ch)
{
	static const unsigned br1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 };
	static const unsigned br2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 };
	static const unsigned sr[3] = { 44100, 48000, 32000 };
	if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0 || ((h[1] >> 1) & 3) != 1) return 0;
	unsigned ver = (h[1] >> 3) & 3, bri = h[2] >> 4, sri = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
	if (ver == 1 || bri == 0 || bri == 15 || sri == 3) return 0;
	unsigned r = sr[sri] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
	*rate = r;
	*ch = (h[3] >> 6) == 3 ? 1 : 2;
	return ver == 3 ? 144000 * br1[bri] / r + pad : 72000 * br2[bri] / r + pad;
}

static double now(void)
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
	unsigned batch = 16, quiet = 0, pause_at = 0, pause_s = 0;
	int o;
	while ((o = getopt(argc, argv, "b:qs:")) != -1) {
		if (o == 'b') batch = atoi(optarg);
		else if (o == 'q') quiet = 1;
		else if (o == 's' && sscanf(optarg, "%u:%u", &pause_at, &pause_s) == 2) ;
		else return 2;
	}
	if (argc - optind != 2 || !batch || batch > AMC_MAX_PACKETS) {
		fprintf(stderr, "usage: n72amcdec [-b packets-per-call] [-q] [-s N:SECONDS] IN.aac|IN.mp3 OUT.pcm|-\n");
		return 2;
	}
	FILE *fi = fopen(argv[optind], "rb");
	FILE *fo = strcmp(argv[optind + 1], "-") ? fopen(argv[optind + 1], "wb") : stdout;
	if (!fi || !fo) { perror("open"); return 1; }
	fseek(fi, 0, SEEK_END);
	long len = ftell(fi);
	rewind(fi);
	uint8_t *d = malloc(len + 16);
	if (fread(d, 1, len, fi) != (size_t)len) { perror("read"); return 1; }

	/* split into packets */
	size_t np = 0, cap = 4096;
	uint32_t *off = malloc(cap * 4), *sz = malloc(cap * 4);
	struct amc_start s = { 0 };
	long i = 0;
	if (len > 10 && !memcmp(d, "ID3", 3))
		i = 10 + ((d[6] & 0x7f) << 21 | (d[7] & 0x7f) << 14 | (d[8] & 0x7f) << 7 | (d[9] & 0x7f));
	int adts = i + 2 < len && d[i] == 0xff && (d[i + 1] & 0xf6) == 0xf0;
	s.codec = adts ? AMC_CODEC_AAC : AMC_CODEC_MP3;
	while (i + 7 <= len) {
		unsigned fl, hl, rate = 0, ch = 0;
		if (adts) {
			if (d[i] != 0xff || (d[i + 1] & 0xf6) != 0xf0) break;
			fl = (d[i + 3] & 3) << 11 | d[i + 4] << 3 | d[i + 5] >> 5;
			hl = (d[i + 1] & 1) ? 7 : 9;
			rate = aac_rates[(d[i + 2] >> 2) & 15];
			ch = (d[i + 2] & 1) << 2 | d[i + 3] >> 6;
			if ((d[i + 2] >> 6) != 1) { fprintf(stderr, "not AAC-LC (profile %d)\n", (d[i + 2] >> 6) + 1); return 1; }
		} else {
			fl = mp3_frame(d + i, &rate, &ch);
			hl = 0;
			if (!fl) { i++; continue; }	/* resync */
		}
		if (fl <= hl || i + fl > len) break;
		if (np == cap) { cap *= 2; off = realloc(off, cap * 4); sz = realloc(sz, cap * 4); }
		off[np] = i + hl; sz[np] = fl - hl; np++;
		if (np == 1) { s.rate = rate; s.channels = ch; }
		i += fl;
	}
	if (!np) { fprintf(stderr, "no packets found\n"); return 1; }

	int fd = open("/dev/amc", O_RDWR);
	if (fd < 0) { perror("/dev/amc"); return 1; }
	double t0 = now();
	if (ioctl(fd, AMC_IOC_START, &s)) { perror("AMC_IOC_START"); return 1; }
	double t1 = now();
	if (!quiet)
		fprintf(stderr, "%s %u Hz %u ch, %zu packets, %u frames each (start %.1f ms)\n",
			adts ? "AAC" : "MP3", s.rate, s.channels, np, s.frames_per_packet, (t1 - t0) * 1e3);
	size_t frame = s.frames_per_packet * s.channels * 2;
	uint8_t *in = malloc(AMC_MAX_INPUT), *out = malloc(frame * batch);
	size_t k = 0, total = 0;
	int paused = 0;
	while (k < np) {
		/* -s N:S: a pause in mid-stream (tests: suspend, a switch) */
		if (pause_at && !paused && k >= pause_at) {
			fprintf(stderr, "pausing after %zu packets for %u s\n", k, pause_s);
			sleep(pause_s);
			paused = 1;
		}
		uint32_t sizes[AMC_MAX_PACKETS], n = 0, b = 0;
		while (k + n < np && n < batch && b + sz[k + n] <= AMC_MAX_INPUT) {
			memcpy(in + b, d + off[k + n], sz[k + n]);
			sizes[n] = sz[k + n]; b += sz[k + n]; n++;
		}
		struct amc_decode dec = {
			.in = (uintptr_t)in, .sizes = (uintptr_t)sizes, .out = (uintptr_t)out,
			.npackets = n, .out_size = frame * batch,
			.flags = k + n == np ? AMC_DECODE_DRAIN : 0,
		};
		if (ioctl(fd, AMC_IOC_DECODE, &dec)) { perror("AMC_IOC_DECODE"); break; }
		fwrite(out, 1, dec.out_bytes, fo);
		total += dec.out_bytes;
		if (dec.error) {
			fprintf(stderr, "packet %zu: decoder error %d, restarting\n", k + dec.packets_done, dec.error);
			if (ioctl(fd, AMC_IOC_START, &s)) { perror("AMC_IOC_START"); break; }
			dec.packets_done++;	/* skip the bad one */
		}
		k += dec.packets_done;
	}
	double t2 = now();
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	double cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
	double secs = (double)total / (s.channels * 2) / s.rate;
	if (!quiet)
		fprintf(stderr, "%zu packets, %.2f s of audio in %.2f s (%.1fx real time), CPU %.2f s (%.1f %% of the audio's duration)\n",
			k, secs, t2 - t1, secs / (t2 - t1), cpu, 100 * cpu / secs);
	fclose(fo);
	return k == np ? 0 : 1;
}
