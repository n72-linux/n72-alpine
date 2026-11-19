// SPDX-License-Identifier: MIT
/*
 * synctime PERIOD [N]: what one SNDRV_PCM_IOCTL_SYNC_PTR costs on the
 * playing built-in card (hw:0,0, 16384-frame buffer, PERIOD-frame periods,
 * silence), by flag set, so that its stages can be told apart:
 *   bare      APPL|AVAIL_MIN        nothing but the call and the copies
 *   pointer   HWSYNC|APPL|AVAIL_MIN + the driver's pointer read
 *   sync      AVAIL_MIN             + the appl pointer applied (unchanged) and the buffer synced
 *   hwsync    HWSYNC                what alsa-lib's hwsync sends: pointer read + sync
 *   plain     0                     what alsa-lib's sync_ptr sends: sync only
 * and getppid() for the cost of a system call alone.
 */
#define __USE_TIME_BITS64 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sound/asound.h>

static double now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/*
 * Something else running between two wakes of a sound thread: 64 KiB of
 * data written and about 48 KiB of code run, more than either cache holds
 * (16 KiB each), so the next calls find neither their code nor their data.
 */
#define E1(i) v += (v << 1) ^ (i);
#define E8(i) E1(i) E1(i + 1) E1(i + 2) E1(i + 3) E1(i + 4) E1(i + 5) E1(i + 6) E1(i + 7)
#define E64(i) E8(i) E8(i + 8) E8(i + 16) E8(i + 24) E8(i + 32) E8(i + 40) E8(i + 48) E8(i + 56)
#define E512(i) E64(i) E64(i + 64) E64(i + 128) E64(i + 192) E64(i + 256) E64(i + 320) E64(i + 384) E64(i + 448)
static volatile unsigned evict_sink;
__attribute__((noinline, optnone)) static void evict(void)
{
	static unsigned char data[65536];
	volatile unsigned v = evict_sink;

	E512(0) E512(512) E512(1024) E512(1536) E512(2048) E512(2560) E512(3072) E512(3584)
	memset(data, (int)v, sizeof(data));
	evict_sink = v + data[v & 65535];
}

int card_open(unsigned long *bufp, unsigned long *perp);
void card_close(void);

int main(int argc, char **argv)
{
	unsigned long period = argc > 1 ? atoi(argv[1]) : 256, buffer = 16384;
	int n = argc > 2 ? atoi(argv[2]) : 3000, i, k, fd;
	static const struct { const char *name; unsigned flags; } sets[] = {
		{ "bare", SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN },
		{ "pointer", SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN },
		{ "sync", SNDRV_PCM_SYNC_PTR_AVAIL_MIN },
		{ "hwsync", SNDRV_PCM_SYNC_PTR_HWSYNC },
		{ "plain", 0 },
	};
	struct snd_pcm_sync_ptr sp;
	double t0, t1;

	fd = card_open(&buffer, &period);
	if (fd < 0)
		return 1;
	printf("hw:0,0 buffer %lu period %lu (%lu periods), %d calls each, struct %u bytes, ioctl 0x%lx\n",
	       (unsigned long)buffer, (unsigned long)period, (unsigned long)(buffer / period), n,
	       (unsigned)sizeof(sp), (unsigned long)SNDRV_PCM_IOCTL_SYNC_PTR);
	t0 = now_us();
	for (i = 0; i < n; i++)
		getppid();
	t1 = now_us();
	printf("  %-8s %6.1f us a call\n", "getppid", (t1 - t0) / n);
	for (k = 0; k < 3; k++) {	/* three rounds: the spread */
		unsigned s;

		for (s = 0; s < sizeof(sets) / sizeof(sets[0]); s++) {
			unsigned long hw0;

			memset(&sp, 0, sizeof(sp));
			sp.flags = SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
			if (ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp) < 0) {
				perror("SYNC_PTR");
				return 1;
			}
			hw0 = sp.s.status.hw_ptr;
			sp.flags = sets[s].flags;	/* (appl_ptr and avail_min as just read: unchanged) */
			t0 = now_us();
			for (i = 0; i < n; i++)
				ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
			t1 = now_us();
			printf("  %-8s %6.1f us a call   (state %d, hw_ptr moved %lu frames in %.0f ms)\n",
			       sets[s].name, (t1 - t0) / n, (int)sp.s.status.state,
			       (unsigned long)(sp.s.status.hw_ptr - hw0), (t1 - t0) / 1000);
		}
	}
	/*
	 * The pointer read against where the hardware is in the buffer: one
	 * call after another over two laps of the buffer, the time of each
	 * put down by the sixteenth of the buffer the pointer was in.
	 */
	{
		double sum[16] = { 0 }, laps_us = 2.0 * buffer / 44100 * 1e6, start;
		int cnt[16] = { 0 };

		memset(&sp, 0, sizeof(sp));
		sp.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
		start = now_us();
		do {
			t0 = now_us();
			ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
			t1 = now_us();
			k = (int)(sp.s.status.hw_ptr % buffer * 16 / buffer);
			sum[k] += t1 - t0;
			cnt[k]++;
		} while (t1 - start < laps_us);
		printf("  pointer read by position in the buffer (sixteenths, us a call):\n   ");
		for (k = 0; k < 16; k++)
			printf(" %.1f", cnt[k] ? sum[k] / cnt[k] : 0.0);
		printf("\n");
	}
	/*
	 * As a sound thread meets it: asleep for a period, then ten calls
	 * (alsa-lib's hwsync flags), the first timed apart from the other
	 * nine; once with nothing in between, once with the caches taken
	 * by other work (evict) before each burst.
	 */
	for (k = 0; k < 2; k++) {
		double first = 0, rest = 0;
		struct timespec nap = { 0, (long)(period * 1e9 / 44100) };
		int bursts = 300, b, j;

		memset(&sp, 0, sizeof(sp));
		sp.flags = SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
		ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
		sp.flags = SNDRV_PCM_SYNC_PTR_HWSYNC;
		for (b = 0; b < bursts; b++) {
			nanosleep(&nap, NULL);
			if (k)
				evict();
			for (j = 0; j < 10; j++) {
				t0 = now_us();
				ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
				t1 = now_us();
				if (j)
					rest += t1 - t0;
				else
					first += t1 - t0;
			}
		}
		printf("  bursts of ten after a period asleep%s: first call %.1f us, the other nine %.1f us each, mean %.1f us\n",
		       k ? ", caches evicted" : "", first / bursts, rest / bursts / 9,
		       (first + rest) / bursts / 10);
	}
	card_close();
	return 0;
}
