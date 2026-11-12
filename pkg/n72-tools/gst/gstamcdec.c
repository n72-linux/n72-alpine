/*
 * amcdec: GStreamer audio decoder on the iPod touch 2G's AMC audio
 * coprocessor (/dev/amc, kernel driver s5l8720-amc).
 *
 * AAC-LC, HE-AAC (v1/v2) in raw stream format (MP4, or ADTS through
 * aacparse), MPEG-1/2 Layer III, and 16-bit ALAC. Output S16LE interleaved.
 * Ranked above fdkaacdec/mpg123audiodec so playbin picks it; registered only
 * where /dev/amc exists. One stream at a time (the coprocessor has one
 * user): a second instance fails to start and decodebin has nothing else
 * to fall back to, so keep the software decoders installed for that case
 * only if two pipelines decode at once.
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

static gboolean amc_restart(GstAmcDec *self)
{
	struct amc_start s = self->start;

	if (ioctl(self->fd, AMC_IOC_START, &s)) {
		GST_ERROR_OBJECT(self, "AMC_IOC_START: %s", g_strerror(errno));
		self->started = FALSE;
		return FALSE;
	}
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
	}
	self->start = s;
	if (!amc_restart(self))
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
	if (!self->started && !amc_restart(self))
		return GST_FLOW_ERROR;
	if (!gst_buffer_map(in, &mi, GST_MAP_READ))
		return GST_FLOW_ERROR;
	if (!mi.size || mi.size > AMC_MAX_INPUT) {
		gst_buffer_unmap(in, &mi);
		return gst_audio_decoder_finish_frame(dec, NULL, 1);
	}
	out = gst_audio_decoder_allocate_output_buffer(dec, self->frame_bytes);
	gst_buffer_map(out, &mo, GST_MAP_WRITE);
	size = mi.size;
	d.in = (guintptr)mi.data;
	d.sizes = (guintptr)&size;
	d.out = (guintptr)mo.data;
	d.npackets = 1;
	d.out_size = mo.size;
	if (ioctl(self->fd, AMC_IOC_DECODE, &d) || d.error || !d.packets_done) {
		GstFlowReturn ret = GST_FLOW_OK;
		GST_WARNING_OBJECT(self, "decode failed: %s, error %d", d.error ? "bitstream" : g_strerror(errno), d.error);
		gst_buffer_unmap(out, &mo);
		gst_buffer_unref(out);
		gst_buffer_unmap(in, &mi);
		self->started = FALSE;	/* the driver needs a new start */
		GST_AUDIO_DECODER_ERROR(dec, 1, STREAM, DECODE, (NULL), ("AMC decode error %d", d.error), ret);
		if (ret == GST_FLOW_OK)
			ret = gst_audio_decoder_finish_frame(dec, NULL, 1);
		return ret;
	}
	gst_buffer_unmap(out, &mo);
	gst_buffer_unmap(in, &mi);
	gst_buffer_set_size(out, d.out_bytes);
	return gst_audio_decoder_finish_frame(dec, out, 1);
}

static void gst_amcdec_flush(GstAudioDecoder *dec, gboolean hard)
{
	GstAmcDec *self = GST_AMCDEC(dec);

	/* the DE keeps the overlap of the previous frames: start over */
	if (self->fd >= 0 && self->started)
		amc_restart(self);
}

static void gst_amcdec_init(GstAmcDec *self)
{
	self->fd = -1;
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
