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
	card_close();
	return 0;
}
