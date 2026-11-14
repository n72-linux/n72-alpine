/*
 * amc-latm.h: MPEG-4 LATM AudioMuxElement for raw AAC-LC access units
 * (ISO/IEC 14496-3 1.7.3), as A2DP AAC carries them over RTP (RFC 3016):
 * muxConfigPresent = 1, the StreamMuxConfig in every element (fdk-aac's
 * TT_MP4_LATM_MCP1 with a header period of 1, which bluez-alsa uses), one
 * program, one layer, one subframe, frameLengthType 0. audioMuxVersion 0
 * or 1 (bluez-alsa's --aac-latm-version, default 1).
 *
 * Header only, shared by n72amcenc and bluez-alsa's AMC encoder.
 */
#ifndef AMC_LATM_H
#define AMC_LATM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct amc_bw {
	uint8_t *p;
	size_t cap, bit;	/* bits written */
	int overflow;
};

/* n <= 8 bits of v at the current position */
static inline void amc_bw_put8(struct amc_bw *w, uint32_t v, unsigned int n)
{
	size_t byte = w->bit >> 3;
	unsigned int off = w->bit & 7;
	unsigned int x = (v & ((1u << n) - 1)) << (16 - off - n);	/* 16-bit window */

	if (byte + (off + n > 8) >= w->cap) {
		w->overflow = 1;
		return;
	}
	if (!off)
		w->p[byte] = 0;
	w->p[byte] |= x >> 8;
	if (off + n > 8)
		w->p[byte + 1] = x & 0xff;
	w->bit += n;
}

static inline void amc_bw_put(struct amc_bw *w, uint32_t v, unsigned int n)
{
	while (n > 8) {
		n -= 8;
		amc_bw_put8(w, v >> n, 8);
	}
	if (n)
		amc_bw_put8(w, v, n);
}

/* LatmGetValue's inverse: bytesForValue (2 bits), then the value */
static inline void amc_bw_latm_value(struct amc_bw *w, uint32_t v)
{
	unsigned int bytes = v < 0x100 ? 1 : v < 0x10000 ? 2 : v < 0x1000000 ? 3 : 4;

	amc_bw_put(w, bytes - 1, 2);
	amc_bw_put(w, v, 8 * bytes);
}

static inline int amc_aac_rate_index(unsigned int rate)
{
	static const unsigned int r[13] = { 96000, 88200, 64000, 48000, 44100, 32000,
					    24000, 22050, 16000, 12000, 11025, 8000, 7350 };
	for (int i = 0; i < 13; i++)
		if (r[i] == rate)
			return i;
	return -1;
}

/* AudioSpecificConfig for AAC-LC: 16 bits */
static inline void amc_bw_asc(struct amc_bw *w, unsigned int rate, unsigned int channels)
{
	amc_bw_put(w, 2, 5);				/* audioObjectType: AAC LC */
	amc_bw_put(w, amc_aac_rate_index(rate), 4);	/* samplingFrequencyIndex */
	amc_bw_put(w, channels, 4);			/* channelConfiguration */
	amc_bw_put(w, 0, 1);				/* frameLengthFlag: 1024 */
	amc_bw_put(w, 0, 1);				/* dependsOnCoreCoder */
	amc_bw_put(w, 0, 1);				/* extensionFlag */
}

/*
 * One AudioMuxElement(1) around one access unit, byte aligned.
 * Returns its length in bytes, or 0 if it does not fit in cap.
 */
static inline size_t amc_latm_element(uint8_t *out, size_t cap, const uint8_t *au, size_t len,
				      unsigned int rate, unsigned int channels, unsigned int version)
{
	struct amc_bw w = { out, cap, 0, 0 };
	size_t n;

	if (amc_aac_rate_index(rate) < 0 || channels < 1 || channels > 2 || version > 1)
		return 0;
	amc_bw_put(&w, 0, 1);			/* useSameStreamMux: no, a StreamMuxConfig follows */
	/* StreamMuxConfig */
	amc_bw_put(&w, version, 1);		/* audioMuxVersion */
	if (version) {
		amc_bw_put(&w, 0, 1);		/* audioMuxVersionA */
		amc_bw_latm_value(&w, 0xff);	/* taraBufferFullness */
	}
	amc_bw_put(&w, 1, 1);			/* allStreamsSameTimeFraming */
	amc_bw_put(&w, 0, 6);			/* numSubFrames - 1 */
	amc_bw_put(&w, 0, 4);			/* numProgram - 1 */
	amc_bw_put(&w, 0, 3);			/* numLayer - 1 */
	if (version)
		amc_bw_latm_value(&w, 16);	/* ascLen: the AudioSpecificConfig's bits */
	amc_bw_asc(&w, rate, channels);
	amc_bw_put(&w, 0, 3);			/* frameLengthType: variable, PayloadLengthInfo */
	amc_bw_put(&w, 0xff, 8);		/* latmBufferFullness */
	amc_bw_put(&w, 0, 1);			/* otherDataPresent */
	amc_bw_put(&w, 0, 1);			/* crcCheckPresent */
	/* PayloadLengthInfo: 255 per full byte, then the rest */
	for (n = len; n >= 255; n -= 255)
		amc_bw_put(&w, 255, 8);
	amc_bw_put(&w, n, 8);
	/* PayloadMux */
	for (n = 0; n < len; n++)
		amc_bw_put(&w, au[n], 8);
	while (w.bit & 7)
		amc_bw_put(&w, 0, 1);		/* byte alignment */
	return w.overflow ? 0 : w.bit >> 3;
}

#endif
