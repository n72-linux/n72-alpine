// SPDX-License-Identifier: MIT
/* The built-in card playing silence (alsa-lib); its descriptor for synctime.c. */
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <alsa/asoundlib.h>

static snd_pcm_t *h;

int card_open(unsigned long *bufp, unsigned long *perp)
{
	snd_pcm_uframes_t period = *perp, buffer = *bufp, boundary;
	snd_pcm_hw_params_t *hw;
	snd_pcm_sw_params_t *sw;
	struct pollfd pfd;
	static short zeros[16384 * 2];
	int err;

	if ((err = snd_pcm_open(&h, "hw:0,0", SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
		fprintf(stderr, "open: %s\n", snd_strerror(err));
		return -1;
	}
	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_hw_params_any(h, hw);
	snd_pcm_hw_params_set_access(h, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
	snd_pcm_hw_params_set_format(h, hw, SND_PCM_FORMAT_S16_LE);
	snd_pcm_hw_params_set_channels(h, hw, 2);
	snd_pcm_hw_params_set_rate(h, hw, 44100, 0);
	snd_pcm_hw_params_set_buffer_size_near(h, hw, &buffer);
	snd_pcm_hw_params_set_period_size_near(h, hw, &period, NULL);
	if ((err = snd_pcm_hw_params(h, hw)) < 0) {
		fprintf(stderr, "hw_params: %s\n", snd_strerror(err));
		return -1;
	}
	snd_pcm_sw_params_alloca(&sw);
	snd_pcm_sw_params_current(h, sw);
	snd_pcm_sw_params_get_boundary(sw, &boundary);
	snd_pcm_sw_params_set_start_threshold(h, sw, 1);
	snd_pcm_sw_params_set_stop_threshold(h, sw, boundary);	/* runs on, as under dmix */
	if (getenv("SYNCTIME_SILENCE")) {
		/* as dmix sets its slave: the kernel silences what was played,
		 * at every pointer update */
		snd_pcm_sw_params_set_silence_threshold(h, sw, 0);
		snd_pcm_sw_params_set_silence_size(h, sw, boundary);
	}
	snd_pcm_sw_params(h, sw);
	if (snd_pcm_writei(h, zeros, buffer) < 0) {
		fprintf(stderr, "write failed\n");
		return -1;
	}
	snd_pcm_poll_descriptors(h, &pfd, 1);
	*bufp = buffer;
	*perp = period;
	return pfd.fd;
}

void card_close(void)
{
	snd_pcm_drop(h);
	snd_pcm_close(h);
}
