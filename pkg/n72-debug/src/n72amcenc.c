/* SPDX-License-Identifier: MIT */
/*
 * n72amcenc: encode 16-bit PCM to AAC-LC on the AMC audio coprocessor
 * (/dev/amc, kernel driver s5l8720-amc).
 *
 *   n72amcenc [-b bitrate] [-n blocks-per-call] [-l latm-version] [-q] [-s N:SECONDS] IN.wav OUT.aac|OUT.loas
 *
 * -s N:SECONDS pauses after N blocks (with the stream started), for tests
 * across a suspend or another stream taking the coprocessor.
 *
 * IN: a 16-bit PCM WAV, mono or stereo, 8-48 kHz. OUT.aac gets ADTS
 * frames, OUT.loas LATM AudioMuxElements (amc-latm.h, as bluez-alsa sends
 * them over A2DP) in a LOAS sync layer, both playable by ffmpeg.
 * Prints the encode time and the CPU time it cost.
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
#include "amc-latm.h"

static double now(void)
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int main(int argc, char **argv)
{
	unsigned bitrate = 256000, per_call = AMC_MAX_ENC_BLOCKS, latmver = 1, quiet = 0;
	unsigned pause_at = 0, pause_s = 0;
	int o;
	while ((o = getopt(argc, argv, "b:n:l:qs:")) != -1) {
		if (o == 's' && sscanf(optarg, "%u:%u", &pause_at, &pause_s) == 2) continue;
		if (o == 'b') bitrate = atoi(optarg);
		else if (o == 'n') per_call = atoi(optarg);
		else if (o == 'l') latmver = atoi(optarg);
		else if (o == 'q') quiet = 1;
		else return 2;
	}
	if (argc - optind != 2 || !per_call || per_call > AMC_MAX_ENC_BLOCKS) {
		fprintf(stderr, "usage: n72amcenc [-b bitrate] [-n blocks-per-call] [-l latm-version] [-q] IN.wav OUT.aac|OUT.loas\n");
		return 2;
	}
	const char *outp = argv[optind + 1];
	size_t ol = strlen(outp);
	int loas = ol > 5 && !strcmp(outp + ol - 5, ".loas");

	FILE *fi = fopen(argv[optind], "rb"), *fo = fopen(outp, "wb");
	if (!fi || !fo) { perror("open"); return 1; }
	fseek(fi, 0, SEEK_END);
	long len = ftell(fi);
	rewind(fi);
	uint8_t *d = malloc(len);
	if (fread(d, 1, len, fi) != (size_t)len) { perror("read"); return 1; }
	/* RIFF: find "fmt " and "data" */
	unsigned rate = 0, ch = 0, bits = 0;
	const uint8_t *pcm = NULL;
	size_t pcmlen = 0;
	if (len < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) { fprintf(stderr, "not a WAV file\n"); return 1; }
	for (long i = 12; i + 8 <= len; ) {
		uint32_t cl = le32(d + i + 4);
		if (!memcmp(d + i, "fmt ", 4)) { ch = d[i + 10] | d[i + 11] << 8; rate = le32(d + i + 12); bits = d[i + 22]; }
		if (!memcmp(d + i, "data", 4)) { pcm = d + i + 8; pcmlen = cl <= (uint32_t)(len - i - 8) ? cl : len - i - 8; break; }
		i += 8 + cl + (cl & 1);
	}
	if (!pcm || bits != 16 || ch < 1 || ch > 2) { fprintf(stderr, "need 16-bit mono or stereo PCM\n"); return 1; }

	int fd = open("/dev/amc", O_RDWR);
	if (fd < 0) { perror("/dev/amc"); return 1; }
	struct amc_start s = { .codec = AMC_CODEC_AACENC, .rate = rate, .channels = ch, .bitrate = bitrate };
	double t0 = now();
	if (ioctl(fd, AMC_IOC_START, &s)) { perror("AMC_IOC_START"); return 1; }
	double t1 = now();
	if (!quiet)
		fprintf(stderr, "AAC-LC %u Hz %u ch at %u bit/s (start %.1f ms)\n", rate, ch, s.bitrate, (t1 - t0) * 1e3);

	size_t block = 1024 * ch * 2, nblocks = (pcmlen + block - 1) / block + 3;	/* + 3 of silence: flush */
	uint8_t *in = calloc(per_call, block), *out = malloc(per_call * AMC_MAX_AU), el[AMC_MAX_AU + 64];
	uint32_t sizes[AMC_MAX_ENC_BLOCKS];
	size_t done = 0, units = 0, bytes = 0, notes = 0;
	unsigned last_note = 0;
	int sri = amc_aac_rate_index(rate);
	int paused = 0;
	while (done < nblocks) {
		/* -s N:S: a pause in mid-stream (tests: suspend, a switch) */
		if (pause_at && !paused && done >= pause_at) {
			fprintf(stderr, "pausing after %zu blocks for %u s\n", done, pause_s);
			sleep(pause_s);
			paused = 1;
		}
		size_t n = nblocks - done < per_call ? nblocks - done : per_call;
		memset(in, 0, n * block);
		size_t from = done * block;
		if (from < pcmlen)
			memcpy(in, pcm + from, pcmlen - from < n * block ? pcmlen - from : n * block);
		struct amc_encode e = {
			.in = (uintptr_t)in, .out = (uintptr_t)out, .sizes = (uintptr_t)sizes,
			.in_bytes = n * block, .out_size = per_call * AMC_MAX_AU,
		};
		if (ioctl(fd, AMC_IOC_ENCODE, &e)) { perror("AMC_IOC_ENCODE"); return 1; }
		if (getenv("AMC_SIZES"))
			for (unsigned k = 0; k < e.packets; k++)
				fprintf(stderr, "au %zu %u\n", units + k, sizes[k]);
		if (e.error) { fprintf(stderr, "block %zu: encoder error %d\n", done + e.blocks_done, e.error); return 1; }
		uint8_t *p = out;
		for (unsigned k = 0; k < e.packets; k++) {
			if (loas) {
				size_t l = amc_latm_element(el + 3, sizeof el - 3, p, sizes[k], rate, ch, latmver);
				if (!l) { fprintf(stderr, "LATM element too big\n"); return 1; }
				el[0] = 0x56; el[1] = 0xe0 | (l >> 8); el[2] = l;	/* LOAS: sync 0x2b7, 13-bit length */
				fwrite(el, 1, l + 3, fo);
			} else {
				unsigned fl = sizes[k] + 7;
				uint8_t h[7] = { 0xff, 0xf1, (1 << 6) | (sri << 2) | (ch >> 2), (ch & 3) << 6 | (fl >> 11),
						 fl >> 3, (fl & 7) << 5 | 0x1f, 0xfc };
				fwrite(h, 1, 7, fo);
				fwrite(p, 1, sizes[k], fo);
			}
			p += sizes[k];
		}
		notes += e.notes;
		if (e.notes)
			last_note = e.last_note;
		units += e.packets;
		bytes += e.out_bytes;
		done += e.blocks_done;
	}
	double t2 = now();
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	double cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
	double secs = (double)pcmlen / (ch * 2) / rate;
	if (!quiet)
		fprintf(stderr, "%zu blocks -> %zu access units, %zu bytes (%.0f bit/s); %.2f s of audio in %.2f s (%.1fx real time), CPU %.2f s (%.1f %%)\n",
			done, units, bytes, bytes * 8.0 / (done * 1024.0 / rate), secs, t2 - t1, secs / (t2 - t1), cpu, 100 * cpu / secs);
	if (!quiet && notes)
		fprintf(stderr, "%zu blocks with encoder status codes (last %u)\n", notes, last_note);
	fclose(fo);
	return 0;
}
