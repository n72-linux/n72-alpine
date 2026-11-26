/* SPDX-License-Identifier: MIT */
/*
 * n72tone: play a sine tone and set ALSA mixer controls without alsa-lib,
 * for the BusyBox initramfs of the iPod touch 2G Linux port.
 *
 *   n72tone -l                          list the controls of card 0
 *   n72tone -c 'Headphone Volume=30,30' set a control (repeatable; integer
 *                                       or boolean values, comma separated)
 *   n72tone [-f hz] [-a dbfs] [-t sec] [-r rate] [-p frames]
 *                                       play a tone on /dev/snd/pcmC0D0p
 *   -n                                  no playback (only -c / -l)
 *   -w                                  write the tone to stdout (raw S16_LE
 *                                       stereo at -r) instead of playing it,
 *                                       for another output: n72tone -w |
 *                                       aplay -q -f S16_LE -c 2 -r 44100
 *   -k                                  keep going for the whole -t time even
 *                                       when writes fail (re-prepare), so the
 *                                       codec stays powered for register pokes
 *
 * Defaults: 440 Hz, -30 dBFS, 3 s, 44100 Hz, period 1024 frames, 4 periods.
 * Uses only the raw ioctl ABI of <sound/asound.h>.
 *
 * Build: n72-alpine/build.sh (static, Alpine armhf).
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

static const char *pcm_dev = "/dev/snd/pcmC0D0p";
static const char *ctl_dev = "/dev/snd/controlC0";

/* ---- controls -------------------------------------------------------- */

static int ctl_find(int fd, const char *name, struct snd_ctl_elem_id *out)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	unsigned int i;

	memset(&list, 0, sizeof(list));
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0)
		return -errno;
	ids = calloc(list.count ? list.count : 1, sizeof(*ids));
	if (!ids)
		return -ENOMEM;
	list.space = list.count;
	list.pids = ids;
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
		free(ids);
		return -errno;
	}
	for (i = 0; i < list.used; i++) {
		if (!name) {
			struct snd_ctl_elem_info info;
			struct snd_ctl_elem_value val;
			unsigned int k;

			memset(&info, 0, sizeof(info));
			info.id = ids[i];
			if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
				continue;
			printf("%3u  %-36s", ids[i].numid, ids[i].name);
			memset(&val, 0, sizeof(val));
			val.id = ids[i];
			if (info.type == SNDRV_CTL_ELEM_TYPE_INTEGER ||
			    info.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
				if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val) == 0)
					for (k = 0; k < info.count; k++)
						printf(" %ld", val.value.integer.value[k]);
				if (info.type == SNDRV_CTL_ELEM_TYPE_INTEGER)
					printf("  [%ld..%ld]", info.value.integer.min,
					       info.value.integer.max);
				else
					printf("  [bool]");
			} else {
				printf("  (type %d)", info.type);
			}
			printf("\n");
			continue;
		}
		if (!strcmp((char *)ids[i].name, name)) {
			*out = ids[i];
			free(ids);
			return 0;
		}
	}
	free(ids);
	return name ? -ENOENT : 0;
}

static int ctl_set(const char *spec)
{
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value val;
	char name[64], *eq, *p;
	unsigned int k;
	int fd, ret;

	eq = strchr(spec, '=');
	if (!eq || eq - spec >= (long)sizeof(name)) {
		fprintf(stderr, "use -c 'Name=value[,value]'\n");
		return -1;
	}
	memcpy(name, spec, eq - spec);
	name[eq - spec] = 0;

	fd = open(ctl_dev, O_RDWR);
	if (fd < 0) {
		perror(ctl_dev);
		return -1;
	}
	memset(&info, 0, sizeof(info));
	ret = ctl_find(fd, name, &info.id);
	if (ret) {
		fprintf(stderr, "no control '%s'\n", name);
		close(fd);
		return -1;
	}
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0) {
		perror("ELEM_INFO");
		close(fd);
		return -1;
	}
	memset(&val, 0, sizeof(val));
	val.id = info.id;
	p = eq + 1;
	for (k = 0; k < info.count && k < 128; k++) {
		long v;

		if (!strncmp(p, "on", 2))
			v = 1;
		else if (!strncmp(p, "off", 3))
			v = 0;
		else
			v = strtol(p, NULL, 0);
		val.value.integer.value[k] = v;
		p = strchr(p, ',');
		if (!p) {
			/* one value given: use it for every channel */
			for (k++; k < info.count && k < 128; k++)
				val.value.integer.value[k] = v;
			break;
		}
		p++;
	}
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0) {
		perror("ELEM_WRITE");
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int ctl_list(void)
{
	int fd = open(ctl_dev, O_RDWR), ret;

	if (fd < 0) {
		perror(ctl_dev);
		return -1;
	}
	ret = ctl_find(fd, NULL, NULL);
	close(fd);
	return ret;
}

/* ---- PCM ------------------------------------------------------------- */

static void param_init(struct snd_pcm_hw_params *p)
{
	int n;

	memset(p, 0, sizeof(*p));
	for (n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++)
		memset(p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits, 0xff,
		       sizeof(p->masks[0].bits));
	for (n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++) {
		struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

		i->min = 0;
		i->max = ~0u;
	}
	p->rmask = ~0u;
}

static void param_mask(struct snd_pcm_hw_params *p, int n, unsigned int bit)
{
	struct snd_mask *m = &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];

	memset(m->bits, 0, sizeof(m->bits));
	m->bits[bit >> 5] |= 1u << (bit & 31);
}

static void param_int(struct snd_pcm_hw_params *p, int n, unsigned int v)
{
	struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = v;
	i->integer = 1;
}

static unsigned int param_get(struct snd_pcm_hw_params *p, int n)
{
	return p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min;
}

static int keep_going;

static int play(unsigned int rate, double freq, double dbfs, double secs,
		unsigned int period)
{
	struct snd_pcm_hw_params hw;
	struct snd_pcm_sw_params sw;
	struct snd_xferi xfer;
	int16_t *buf;
	unsigned int buffer, total, done = 0, i;
	double amp = 32767.0 * pow(10.0, dbfs / 20.0), phase = 0, step;
	int fd, ret;

	fd = open(pcm_dev, O_RDWR);
	if (fd < 0) {
		perror(pcm_dev);
		return -1;
	}
	param_init(&hw);
	param_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	param_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	param_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	param_int(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	param_int(&hw, SNDRV_PCM_HW_PARAM_RATE, rate);
	param_int(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
	param_int(&hw, SNDRV_PCM_HW_PARAM_PERIODS, 4);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		perror("HW_PARAMS (try another -r/-p)");
		close(fd);
		return -1;
	}
	buffer = param_get(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
	period = param_get(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	printf("pcm: %u Hz, S16_LE stereo, period %u, buffer %u frames\n",
	       param_get(&hw, SNDRV_PCM_HW_PARAM_RATE), period, buffer);

	memset(&sw, 0, sizeof(sw));
	sw.period_step = 1;
	sw.avail_min = period;
	sw.start_threshold = buffer;
	sw.stop_threshold = buffer;
	sw.boundary = buffer;
	while (sw.boundary * 2 <= 0x7fffffffUL - buffer)
		sw.boundary *= 2;
	sw.proto = SNDRV_PCM_VERSION;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
		perror("SW_PARAMS");
		close(fd);
		return -1;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		perror("PREPARE");
		close(fd);
		return -1;
	}

	buf = malloc(period * 2 * sizeof(*buf));
	if (!buf) {
		close(fd);
		return -1;
	}
	step = 2 * M_PI * freq / rate;
	total = (unsigned int)(secs * rate);
	while (done < total) {
		unsigned int n = total - done < period ? total - done : period;

		for (i = 0; i < n; i++) {
			int16_t s = (int16_t)(amp * sin(phase));

			buf[2 * i] = s;
			buf[2 * i + 1] = s;
			phase += step;
			if (phase > 2 * M_PI)
				phase -= 2 * M_PI;
		}
		/* pad the last chunk with silence to a full period */
		for (; i < period; i++)
			buf[2 * i] = buf[2 * i + 1] = 0;
		xfer.buf = buf;
		xfer.frames = period;
		xfer.result = 0;
		ret = ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer);
		if (ret < 0) {
			if (errno == EPIPE) {
				fprintf(stderr, "underrun, re-preparing\n");
				ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
				continue;
			}
			perror("WRITEI_FRAMES");
			if (!keep_going)
				break;
			/* stuck: count the time anyway and try again */
			fprintf(stderr, "keeping the stream open, re-preparing\n");
			sleep(1);
			done += rate;
			ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
			continue;
		}
		done += n;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0)
		perror("DRAIN");
	free(buf);
	close(fd);
	return 0;
}

/* the tone as raw S16_LE stereo on stdout */
static int write_tone(unsigned int rate, double freq, double dbfs, double secs)
{
	double amp = 32767.0 * pow(10.0, dbfs / 20.0), phase = 0, step = 2 * M_PI * freq / rate;
	unsigned int total = (unsigned int)(secs * rate), i;
	int16_t frame[2];

	for (i = 0; i < total; i++) {
		frame[0] = frame[1] = (int16_t)(amp * sin(phase));
		phase += step;
		if (phase > 2 * M_PI)
			phase -= 2 * M_PI;
		if (fwrite(frame, sizeof(frame), 1, stdout) != 1)
			return -1;
	}
	return fflush(stdout) ? -1 : 0;
}

int main(int argc, char **argv)
{
	unsigned int rate = 44100, period = 1024;
	double freq = 440, dbfs = -30, secs = 3;
	int opt, noplay = 0, to_stdout = 0;

	while ((opt = getopt(argc, argv, "lnkwc:f:a:t:r:p:D:")) != -1) {
		switch (opt) {
		case 'w':
			to_stdout = 1;
			break;
		case 'k':
			keep_going = 1;
			break;
		case 'l':
			if (ctl_list())
				return 1;
			noplay = 1;
			break;
		case 'n':
			noplay = 1;
			break;
		case 'c':
			if (ctl_set(optarg))
				return 1;
			break;
		case 'f':
			freq = atof(optarg);
			break;
		case 'a':
			dbfs = atof(optarg);
			if (dbfs > 0)
				dbfs = 0;
			break;
		case 't':
			secs = atof(optarg);
			break;
		case 'r':
			rate = atoi(optarg);
			break;
		case 'p':
			period = atoi(optarg);
			break;
		case 'D':
			pcm_dev = optarg;
			break;
		default:
			fprintf(stderr, "usage: %s [-l] [-n] [-k] [-c Name=val] [-f hz] [-a dbfs] "
				"[-t sec] [-r rate] [-p frames] [-D pcmdev]\n", argv[0]);
			return 1;
		}
	}
	if (noplay)
		return 0;
	if (to_stdout)
		return write_tone(rate, freq, dbfs, secs) ? 1 : 0;
	return play(rate, freq, dbfs, secs, period) ? 1 : 0;
}
