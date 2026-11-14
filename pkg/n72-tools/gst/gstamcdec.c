/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * amcdec: GStreamer audio decoder on the iPod touch 2G's AMC audio
 * coprocessor (/dev/amc, kernel driver s5l8720-amc).
 *
 * AAC-LC, HE-AAC (v1/v2) in raw stream format (MP4, or ADTS through
 * aacparse), MPEG-1/2 Layer III, and 16-bit ALAC. Output S16LE interleaved.
 * Ranked above fdkaacdec/mpg123audiodec so playbin picks it; registered only
 * where /dev/amc exists. Several streams share the coprocessor, but its
 * AAC encoder (Bluetooth AAC) has priority: while it runs the driver
 * refuses decoders with EBUSY, and this element then decodes the same
 * stream on the CPU (libfdk-aac for AAC-LC, libmpg123 for MP3: the same
 * output), going back to the coprocessor after the next seek or restart
 * if it is free. HE-AAC (the device's fdk-aac has no SBR decoder: it
 * would play the 22 kHz core), ALAC and Audible never go to the CPU; the
 * driver lets them share the coprocessor with the encoder.
 *
 *   gst-launch-1.0 filesrc location=x.m4a ! qtdemux ! amcdec ! autoaudiosink
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <gst/gst.h>
#include <gst/audio/audio.h>
#include <gst/audio/gstaudiodecoder.h>
#include <gst/base/gstbitreader.h>
#include <linux/s5l8720-amc.h>
#include <fdk-aac/aacdecoder_lib.h>
#include <mpg123.h>

#define PACKAGE "n72-amc"
#define GST_TYPE_AMCDEC (gst_amcdec_get_type())
G_DECLARE_FINAL_TYPE(GstAmcDec, gst_amcdec, GST, AMCDEC, GstAudioDecoder)

GST_DEBUG_CATEGORY_STATIC(amcdec_debug);
#define GST_CAT_DEFAULT amcdec_debug

struct _GstAmcDec {
	GstAudioDecoder parent;
	int fd;
	struct amc_start start;
	gboolean started;
	gsize frame_bytes;
	/* on the CPU while the coprocessor encodes */
	gboolean sw;
	HANDLE_AACDECODER aac;
	mpg123_handle *mh;
	guint8 asc[64];
	guint asc_len;
	/* the last packets decoded on the coprocessor: they prime the CPU
	 * decoder at a handover (overlap-add, MP3's bit reservoir) */
	GstBuffer *hist[3];
	guint64 packets;
	guint64 handover_at;		/* AMCDEC_HANDOVER=N (tests): at packet N */
};

G_DEFINE_TYPE(GstAmcDec, gst_amcdec, GST_TYPE_AUDIO_DECODER)

static GstStaticPadTemplate sink_tmpl = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
	GST_STATIC_CAPS("audio/mpeg, mpegversion=(int)4, stream-format=(string)raw, "
			"rate=(int)[8000,48000], channels=(int)[1,2]; "
			"audio/mpeg, mpegversion=(int)1, layer=(int)3, parsed=(boolean)true, "
			"rate=(int)[8000,48000], channels=(int)[1,2]; "
			"audio/x-alac, rate=(int)[8000,96000], channels=(int)[1,2]"));

static GstStaticPadTemplate src_tmpl = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS,
	GST_STATIC_CAPS("audio/x-raw, format=(string)S16LE, layout=(string)interleaved, "
			"rate=(int)[8000,48000], channels=(int)[1,2]"));

static const guint aac_rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
				     22050, 16000, 12000, 11025, 8000, 7350 };

static guint asc_rate(GstBitReader *br)
{
	guint8 i = 0;
	guint32 r = 0;
	if (!gst_bit_reader_get_bits_uint8(br, &i, 4))
		return 0;
	if (i == 15)
		return gst_bit_reader_get_bits_uint32(br, &r, 24) ? r : 0;
	return aac_rates[i];
}

static guint asc_aot(GstBitReader *br)
{
	guint8 a = 0, e = 0;
	gst_bit_reader_get_bits_uint8(br, &a, 5);
	if (a == 31 && gst_bit_reader_get_bits_uint8(br, &e, 6))
		a = 32 + e;
	return a;
}

/* AudioSpecificConfig: AAC-LC or HE-AAC (explicit or backward-compatible SBR/PS) */
static gboolean parse_asc(GstBuffer *cd, struct amc_start *s)
{
	GstMapInfo m;
	GstBitReader br;
	guint aot, rate, ext_rate = 0, ch;
	guint8 c = 0;
	gboolean sbr = FALSE, ps = FALSE;

	if (!cd || !gst_buffer_map(cd, &m, GST_MAP_READ))
		return FALSE;
	gst_bit_reader_init(&br, m.data, m.size);
	aot = asc_aot(&br);
	rate = asc_rate(&br);
	gst_bit_reader_get_bits_uint8(&br, &c, 4);
	ch = c;
	if (aot == 5 || aot == 29) {
		sbr = TRUE;
		ps = aot == 29;
		ext_rate = asc_rate(&br);
		aot = asc_aot(&br);
	}
	if (aot == 2 && gst_bit_reader_skip(&br, 3)) {	/* GASpecificConfig, then extensions */
		guint16 sync = 0;
		guint8 b = 0;
		while (gst_bit_reader_get_remaining(&br) >= 16 &&
		       gst_bit_reader_peek_bits_uint16(&br, &sync, 11)) {
			if (sync == 0x2b7) {
				gst_bit_reader_skip(&br, 11);
				if (asc_aot(&br) == 5 && gst_bit_reader_get_bits_uint8(&br, &b, 1) && b) {
					sbr = TRUE;
					ext_rate = asc_rate(&br);
				}
			} else if (sync == 0x548) {
				gst_bit_reader_skip(&br, 11);
				if (gst_bit_reader_get_bits_uint8(&br, &b, 1) && b)
					ps = TRUE;
			} else
				break;
		}
	}
	gst_buffer_unmap(cd, &m);
	if (aot != 2 || ch < 1 || ch > 2)
		return FALSE;
	if (sbr) {
		s->codec = AMC_CODEC_HEAAC;
		s->rate = ext_rate ? ext_rate : 2 * rate;
		s->channels = ps ? 2 : ch;
		s->flags = ps ? AMC_START_PS : 0;
	} else {
		s->codec = AMC_CODEC_AAC;
		s->rate = rate;
		s->channels = ch;
	}
	return TRUE;
}

static void hist_clear(GstAmcDec *self)
{
	for (guint i = 0; i < G_N_ELEMENTS(self->hist); i++)
		gst_clear_buffer(&self->hist[i]);
}



static void hist_push(GstAmcDec *self, GstBuffer *in)
{
	gst_clear_buffer(&self->hist[0]);
	memmove(self->hist, self->hist + 1, sizeof(self->hist) - sizeof(self->hist[0]));
	self->hist[G_N_ELEMENTS(self->hist) - 1] = gst_buffer_ref(in);
}

static gssize sw_decode(GstAmcDec *self, const guint8 *in, gsize len, guint8 *out, gsize cap);

static void sw_feed(GstAmcDec *self, GstBuffer *b, guint8 *scratch)
{
	GstMapInfo m;

	if (b && gst_buffer_map(b, &m, GST_MAP_READ)) {
		sw_decode(self, m.data, m.size, scratch, 0x4000);
		gst_buffer_unmap(b, &m);
	}
}

/*
 * Mid-stream: run the CPU decoder through earlier packets, output dropped.
 * AAC-LC needs one packet of overlap, MP3 up to three for its bit
 * reservoir.
 */
static void sw_prime(GstAmcDec *self)
{
	guint8 *scratch = g_malloc(0x4000);
	guint n = G_N_ELEMENTS(self->hist);

	for (guint i = self->start.codec == AMC_CODEC_AAC ? n - 1 : 0; i < n; i++)
		sw_feed(self, self->hist[i], scratch);
	g_free(scratch);
	hist_clear(self);
}

static void sw_close(GstAmcDec *self)
{
	if (self->aac)
		aacDecoder_Close(self->aac);
	self->aac = NULL;
	if (self->mh)
		mpg123_delete(self->mh);
	self->mh = NULL;
	self->sw = FALSE;
}

/* the same stream on the CPU: the coprocessor is busy encoding */
static gboolean sw_open(GstAmcDec *self)
{
	const struct amc_start *s = &self->start;

	sw_close(self);
	if (s->codec == AMC_CODEC_AAC) {
		UCHAR *conf = self->asc;
		UINT len = self->asc_len;

		/*
		 * The coprocessor adds no delay: neither may this. fdk's PCM
		 * limiter (on by default) delays its output by its 15 ms
		 * lookahead, which a handover would play twice.
		 */
		self->aac = aacDecoder_Open(TT_MP4_RAW, 1);
		if (!self->aac || aacDecoder_ConfigRaw(self->aac, &conf, &len) != AAC_DEC_OK ||
		    aacDecoder_SetParam(self->aac, AAC_PCM_LIMITER_ENABLE, 0) != AAC_DEC_OK ||
		    aacDecoder_SetParam(self->aac, AAC_PCM_MIN_OUTPUT_CHANNELS, s->channels) != AAC_DEC_OK ||
		    aacDecoder_SetParam(self->aac, AAC_PCM_MAX_OUTPUT_CHANNELS, s->channels) != AAC_DEC_OK) {
			GST_ERROR_OBJECT(self, "fdk-aac decoder setup failed");
			sw_close(self);
			return FALSE;
		}
	} else if (s->codec == AMC_CODEC_MP3) {
		mpg123_init();
		self->mh = mpg123_new(NULL, NULL);
		/* frame for frame like the coprocessor: no gapless trimming */
		if (!self->mh || mpg123_param(self->mh, MPG123_ADD_FLAGS, MPG123_QUIET, 0) != MPG123_OK ||
		    mpg123_param(self->mh, MPG123_REMOVE_FLAGS, MPG123_GAPLESS, 0) != MPG123_OK ||
		    /* a frame out as soon as it is in, as on the coprocessor */
		    mpg123_param(self->mh, MPG123_ADD_FLAGS, MPG123_NO_READAHEAD, 0) != MPG123_OK ||
		    mpg123_format_none(self->mh) != MPG123_OK ||
		    mpg123_format(self->mh, s->rate, s->channels == 1 ? MPG123_MONO : MPG123_STEREO,
				  MPG123_ENC_SIGNED_16) != MPG123_OK ||
		    mpg123_open_feed(self->mh) != MPG123_OK) {
			GST_ERROR_OBJECT(self, "mpg123 decoder setup failed");
			sw_close(self);
			return FALSE;
		}
	} else {
		return FALSE;
	}
	GST_INFO_OBJECT(self, "the coprocessor is encoding: decoding on the CPU");
	self->sw = TRUE;
	return TRUE;
}

/* one packet on the CPU: the PCM bytes written to out */
static gssize sw_decode(GstAmcDec *self, const guint8 *in, gsize len, guint8 *out, gsize cap)
{
	if (self->aac) {
		UCHAR *p = (UCHAR *)in;
		UINT size = len, valid = len;
		CStreamInfo *si;

		if (aacDecoder_Fill(self->aac, &p, &size, &valid) != AAC_DEC_OK ||
		    aacDecoder_DecodeFrame(self->aac, (INT_PCM *)out, cap / sizeof(INT_PCM), 0) != AAC_DEC_OK ||
		    !(si = aacDecoder_GetStreamInfo(self->aac)))
			return -1;
		/* not at the stream's rate (SBR not set up): never play it */
		if ((guint)si->sampleRate != self->start.rate || (guint)si->numChannels != self->start.channels) {
			GST_WARNING_OBJECT(self, "CPU decoder at %d Hz, %d ch: frame dropped",
					   si->sampleRate, si->numChannels);
			return 0;
		}
		return (gssize)si->frameSize * si->numChannels * sizeof(INT_PCM);
	}
	if (self->mh) {
		size_t done = 0, got;
		int r = mpg123_decode(self->mh, in, len, out, cap, &done);

		while (r == MPG123_NEW_FORMAT || (r == MPG123_OK && done < cap)) {
			got = 0;
			r = mpg123_decode(self->mh, NULL, 0, out + done, cap - done, &got);
			done += got;
			if (!got && r != MPG123_NEW_FORMAT)
				break;
		}
		return r == MPG123_ERR ? -1 : (gssize)done;
	}
	return -1;
}

static gboolean amc_restart(GstAmcDec *self)
{
	struct amc_start s = self->start;

	if (ioctl(self->fd, AMC_IOC_START, &s)) {
		self->started = FALSE;
		/* the encoder has the coprocessor: carry on on the CPU */
		if (errno == EBUSY && sw_open(self)) {
			self->frame_bytes = (s.codec == AMC_CODEC_MP3 ? 1152 : 1024) * s.channels * 2;
			return FALSE;
		}
		GST_ERROR_OBJECT(self, "AMC_IOC_START: %s", g_strerror(errno));
		return FALSE;
	}
	sw_close(self);
	self->start.frames_per_packet = s.frames_per_packet;
	self->frame_bytes = s.frames_per_packet * s.channels * 2;
	self->started = TRUE;
	return TRUE;
}

static gboolean gst_amcdec_start(GstAudioDecoder *dec)
{
	GstAmcDec *self = GST_AMCDEC(dec);

	self->fd = open("/dev/amc", O_RDWR | O_CLOEXEC);
	if (self->fd < 0) {
		GST_ELEMENT_ERROR(self, RESOURCE, OPEN_READ_WRITE, ("Cannot open the audio coprocessor"),
				  ("/dev/amc: %s", g_strerror(errno)));
		return FALSE;
	}
	self->started = FALSE;
	return TRUE;
}

static gboolean gst_amcdec_stop(GstAudioDecoder *dec)
{
	GstAmcDec *self = GST_AMCDEC(dec);

	if (self->fd >= 0)
		close(self->fd);
	self->fd = -1;
	self->started = FALSE;
	sw_close(self);
	hist_clear(self);
	return TRUE;
}

static gboolean gst_amcdec_set_format(GstAudioDecoder *dec, GstCaps *caps)
{
	GstAmcDec *self = GST_AMCDEC(dec);
	GstStructure *st = gst_caps_get_structure(caps, 0);
	const GValue *v = gst_structure_get_value(st, "codec_data");
	GstBuffer *cd = v ? gst_value_get_buffer(v) : NULL;
	struct amc_start s = { 0 };
	gint rate = 0, ch = 0;
	GstAudioInfo info;

	gst_structure_get_int(st, "rate", &rate);
	gst_structure_get_int(st, "channels", &ch);
	if (gst_structure_has_name(st, "audio/x-alac")) {
		GstMapInfo m;
		const guint8 *c;
		if (!cd || !gst_buffer_map(cd, &m, GST_MAP_READ))
			return FALSE;
		/* the 'alac' atom (36 bytes, with its header) or its 24-byte body */
		c = m.size >= 36 && !memcmp(m.data + 4, "alac", 4) ? m.data + 12 :
		    m.size >= 24 ? m.data : NULL;
		if (!c || GST_READ_UINT32_BE(c) != 4096 || c[5] != 16 || c[9] < 1 || c[9] > 2) {
			GST_INFO_OBJECT(self, "ALAC: only 16-bit, 4096 frames per packet");
			gst_buffer_unmap(cd, &m);
			return FALSE;
		}
		s.codec = AMC_CODEC_ALAC;
		memcpy(s.cookie, c + 5, 4);	/* bitDepth pb mb kb */
		s.channels = c[9];
		s.rate = GST_READ_UINT32_BE(c + 20);
		gst_buffer_unmap(cd, &m);
	} else if (gst_structure_has_field(st, "layer")) {
		s.codec = AMC_CODEC_MP3;
		s.rate = rate;
		s.channels = ch;
	} else if (!parse_asc(cd, &s)) {
		GST_INFO_OBJECT(self, "AAC: not LC/HE-AAC or no codec_data");
		return FALSE;
	} else {
		/* the AudioSpecificConfig, for the CPU decoder if it comes to that */
		self->asc_len = MIN(gst_buffer_get_size(cd), sizeof(self->asc));
		gst_buffer_extract(cd, 0, self->asc, self->asc_len);
	}
	self->start = s;
	sw_close(self);
	hist_clear(self);
	self->packets = 0;
	if (!amc_restart(self) && !self->sw)
		return FALSE;
	GST_INFO_OBJECT(self, "codec %u, %u Hz, %u channels, %u frames per packet",
			s.codec, s.rate, s.channels, self->start.frames_per_packet);
	gst_audio_info_init(&info);
	gst_audio_info_set_format(&info, GST_AUDIO_FORMAT_S16LE, s.rate, s.channels, NULL);
	return gst_audio_decoder_set_output_format(dec, &info);
}

static GstFlowReturn gst_amcdec_handle_frame(GstAudioDecoder *dec, GstBuffer *in)
{
	GstAmcDec *self = GST_AMCDEC(dec);
	GstMapInfo mi, mo;
	GstBuffer *out;
	struct amc_decode d = { 0 };
	guint32 size;

	if (!in)	/* drain: nothing is held back */
		return GST_FLOW_OK;
	if (!self->started && !self->sw && !amc_restart(self) && !self->sw)
		return GST_FLOW_ERROR;
	if (!gst_buffer_map(in, &mi, GST_MAP_READ))
		return GST_FLOW_ERROR;
	if (!mi.size || mi.size > AMC_MAX_INPUT) {
		gst_buffer_unmap(in, &mi);
		return gst_audio_decoder_finish_frame(dec, NULL, 1);
	}
	out = gst_audio_decoder_allocate_output_buffer(dec, self->frame_bytes);
	gst_buffer_map(out, &mo, GST_MAP_WRITE);
	if (!self->sw && self->handover_at && self->packets == self->handover_at) {
		/* tests: as if the encoder took the coprocessor now */
		if (sw_open(self)) {
			self->started = FALSE;
			sw_prime(self);
		}
	}
	self->packets++;
	if (!self->sw) {
		size = mi.size;
		d.in = (guintptr)mi.data;
		d.sizes = (guintptr)&size;
		d.out = (guintptr)mo.data;
		d.npackets = 1;
		d.out_size = mo.size;
		if (ioctl(self->fd, AMC_IOC_DECODE, &d) == 0 && !d.error && d.packets_done) {
			gst_buffer_unmap(out, &mo);
			gst_buffer_unmap(in, &mi);
			gst_buffer_set_size(out, d.out_bytes);
			hist_push(self, in);
			return gst_audio_decoder_finish_frame(dec, out, 1);
		}
		/* the encoder took the coprocessor: this packet and on, on the CPU,
		 * primed with the last ones so that the sound goes on seamlessly */
		if (errno == EBUSY && !d.error && sw_open(self)) {
			self->started = FALSE;
			sw_prime(self);
		}
	}
	if (self->sw) {
		gssize n = sw_decode(self, mi.data, mi.size, mo.data, mo.size);

		gst_buffer_unmap(out, &mo);
		gst_buffer_unmap(in, &mi);
		if (n <= 0) {
			GstFlowReturn ret = GST_FLOW_OK;

			gst_buffer_unref(out);
			if (n < 0)
				GST_AUDIO_DECODER_ERROR(dec, 1, STREAM, DECODE, (NULL), ("CPU decode error"), ret);
			return ret == GST_FLOW_OK ? gst_audio_decoder_finish_frame(dec, NULL, 1) : ret;
		}
		gst_buffer_set_size(out, n);
		return gst_audio_decoder_finish_frame(dec, out, 1);
	}
	gst_buffer_unmap(out, &mo);
	gst_buffer_unref(out);
	gst_buffer_unmap(in, &mi);
	{
		GstFlowReturn ret = GST_FLOW_OK;

		GST_WARNING_OBJECT(self, "decode failed: %s, error %d", d.error ? "bitstream" : g_strerror(errno), d.error);
		self->started = FALSE;	/* the driver needs a new start */
		GST_AUDIO_DECODER_ERROR(dec, 1, STREAM, DECODE, (NULL), ("AMC decode error %d", d.error), ret);
		if (ret == GST_FLOW_OK)
			ret = gst_audio_decoder_finish_frame(dec, NULL, 1);
		return ret;
	}
}

static void gst_amcdec_flush(GstAudioDecoder *dec, gboolean hard)
{
	GstAmcDec *self = GST_AMCDEC(dec);

	/* the DE keeps the overlap of the previous frames: start over (on the
	 * coprocessor again if the encoder has let go of it) */
	hist_clear(self);
	if (self->fd >= 0 && (self->started || self->sw))
		amc_restart(self);
}

static void gst_amcdec_init(GstAmcDec *self)
{
	const char *h = g_getenv("AMCDEC_HANDOVER");

	self->fd = -1;
	self->handover_at = h ? g_ascii_strtoull(h, NULL, 10) : 0;
	gst_audio_decoder_set_needs_format(GST_AUDIO_DECODER(self), TRUE);
	gst_audio_decoder_set_drainable(GST_AUDIO_DECODER(self), TRUE);
	gst_audio_decoder_set_tolerance(GST_AUDIO_DECODER(self), 20 * GST_MSECOND);
	GST_PAD_SET_ACCEPT_TEMPLATE(GST_AUDIO_DECODER_SINK_PAD(self));
}

static void gst_amcdec_class_init(GstAmcDecClass *klass)
{
	GstElementClass *ec = GST_ELEMENT_CLASS(klass);
	GstAudioDecoderClass *ac = GST_AUDIO_DECODER_CLASS(klass);

	gst_element_class_add_static_pad_template(ec, &sink_tmpl);
	gst_element_class_add_static_pad_template(ec, &src_tmpl);
	gst_element_class_set_static_metadata(ec, "AMC audio decoder", "Codec/Decoder/Audio/Hardware",
		"MP3, AAC, HE-AAC and ALAC on the S5L8720 audio coprocessor", "n72");
	ac->start = gst_amcdec_start;
	ac->stop = gst_amcdec_stop;
	ac->set_format = gst_amcdec_set_format;
	ac->handle_frame = gst_amcdec_handle_frame;
	ac->flush = gst_amcdec_flush;
}

static gboolean plugin_init(GstPlugin *plugin)
{
	GST_DEBUG_CATEGORY_INIT(amcdec_debug, "amcdec", 0, "AMC audio decoder");
	gst_plugin_add_dependency_simple(plugin, NULL, "/dev", "amc", GST_PLUGIN_DEPENDENCY_FLAG_NONE);
	if (access("/dev/amc", F_OK))
		return TRUE;	/* not on this machine: nothing to register */
	return gst_element_register(plugin, "amcdec", GST_RANK_PRIMARY + 10, GST_TYPE_AMCDEC);
}

GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, amc, "S5L8720 AMC hardware audio decoding",
		  plugin_init, "1.0", "LGPL", PACKAGE, "local")
