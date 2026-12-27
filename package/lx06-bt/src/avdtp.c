/* AVDTP signalling acceptor (AVDTP 1.3 §8) for an SBC and an AAC Sink SEP. The phone (INT) drives the procedure:
 * DISCOVER -> GET_(ALL_)CAPABILITIES -> SET_CONFIGURATION -> OPEN (then the media channel) -> START,
 * with SUSPEND / START, CLOSE or ABORT. Every command is answered, also in a wrong state. */
#include "avdtp.h"
#include <string.h>

#define MSG_CMD 0
#define MSG_GENERAL_REJECT 1
#define MSG_ACCEPT 2
#define MSG_REJECT 3

#define SIG_DISCOVER 0x01
#define SIG_GET_CAPABILITIES 0x02
#define SIG_SET_CONFIGURATION 0x03
#define SIG_GET_CONFIGURATION 0x04
#define SIG_RECONFIGURE 0x05
#define SIG_OPEN 0x06
#define SIG_START 0x07
#define SIG_CLOSE 0x08
#define SIG_SUSPEND 0x09
#define SIG_ABORT 0x0a
#define SIG_SECURITY_CONTROL 0x0b
#define SIG_GET_ALL_CAPABILITIES 0x0c
#define SIG_DELAY_REPORT 0x0d

#define CAT_MEDIA_TRANSPORT 0x01
#define CAT_MEDIA_CODEC 0x07
#define CAT_DELAY_REPORTING 0x08

#define ERR_BAD_ACP_SEID 0x12
#define ERR_SEP_IN_USE 0x13
#define ERR_SEP_NOT_IN_USE 0x14
#define ERR_BAD_SERV_CATEGORY 0x17
#define ERR_BAD_PAYLOAD_FORMAT 0x18
#define ERR_NOT_SUPPORTED_COMMAND 0x19
#define ERR_INVALID_CAPABILITIES 0x1a
#define ERR_BAD_STATE 0x31
/* A2DP codec errors */
#define ERR_INVALID_CODEC_TYPE 0xc1
#define ERR_NOT_SUPPORTED_CODEC_TYPE 0xc2
#define ERR_INVALID_SAMPLING_FREQUENCY 0xc3
#define ERR_INVALID_CHANNEL_MODE 0xc5
#define ERR_INVALID_SUBBANDS 0xc7
#define ERR_INVALID_ALLOCATION_METHOD 0xc9
#define ERR_INVALID_MINIMUM_BITPOOL 0xcb
#define ERR_INVALID_MAXIMUM_BITPOOL 0xcd
#define ERR_NOT_SUPPORTED_SAMPLING_FREQUENCY 0xc4
#define ERR_INVALID_OBJECT_TYPE 0xd6
#define ERR_NOT_SUPPORTED_OBJECT_TYPE 0xd7
#define ERR_INVALID_CHANNELS 0xd8
#define ERR_INVALID_BLOCK_LENGTH 0xdd

#define SBC_MIN_BITPOOL 2
#define SBC_MAX_BITPOOL 53	/* "high quality" joint stereo 44.1/48 kHz */

/* our capability: every SBC option (A2DP sinks must accept 44.1 and 48 kHz and all channel modes) */
static const uint8_t sbc_caps[4] = { 0xff, 0xff, SBC_MIN_BITPOOL, SBC_MAX_BITPOOL };
/* AAC (A2DP 1.3 §4.5): MPEG-2 and MPEG-4 AAC LC; 44.1 / 48 kHz (what sinks must take); mono / stereo;
 * VBR; up to 320 kbit/s (Android's cap; phones also size frames to the media MTU) */
#define AAC_MAX_BITRATE 320000
static const uint8_t aac_caps[6] = { 0xc0, 0x01, 0x80 | 0x0c, 0x80 | (AAC_MAX_BITRATE >> 16),
				     (uint8_t)(AAC_MAX_BITRATE >> 8), (uint8_t)AAC_MAX_BITRATE };
static const int aac_rates[12] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100,
				   48000, 64000, 88200, 96000 };
static int offer_aac = 1;

void avdtp_reset(struct avdtp *a) { memset(a, 0, sizeof *a); }
void avdtp_offer_aac(int on) { offer_aac = on; }

static int our_seid(uint8_t seid) { return seid == AVDTP_SEID_SBC || (offer_aac && seid == AVDTP_SEID_AAC); }
static uint8_t codec_of(uint8_t seid) { return seid == AVDTP_SEID_AAC ? A2DP_CODEC_AAC : A2DP_CODEC_SBC; }

static int one_bit(uint8_t v) { return v && !(v & (v - 1)); }

int avdtp_rate(const struct sbc_conf *c)
{
	switch (c->freq) {
	case 0x80: return 16000;
	case 0x40: return 32000;
	case 0x20: return 44100;
	case 0x10: return 48000;
	}
	return 0;
}

int avdtp_channels(const struct sbc_conf *c) { return c->mode == 0x08 ? 1 : 2; }

static size_t hdr(uint8_t *out, uint8_t label, uint8_t type, uint8_t sig)
{
	out[0] = (uint8_t)(label << 4 | type);	/* packet type: single */
	out[1] = sig;
	return 2;
}

static size_t reject(uint8_t *out, uint8_t label, uint8_t sig, uint8_t err)
{
	size_t k = hdr(out, label, MSG_REJECT, sig);
	out[k++] = err;
	return k;
}

/* Delay Reporting is not offered: it needs us to send DELAY_REPORT as the initiator. */
static size_t caps(uint8_t *out, size_t k, uint8_t type, const uint8_t *codec, size_t len)
{
	out[k++] = CAT_MEDIA_TRANSPORT;
	out[k++] = 0;
	out[k++] = CAT_MEDIA_CODEC;
	out[k++] = (uint8_t)(2 + len);
	out[k++] = 0x00;	/* media type audio << 4 */
	out[k++] = type;
	memcpy(out + k, codec, len);
	return k + len;
}

static size_t seid_caps(uint8_t *out, size_t k, uint8_t seid)
{
	return seid == AVDTP_SEID_AAC ? caps(out, k, A2DP_CODEC_AAC, aac_caps, sizeof aac_caps) :
					caps(out, k, A2DP_CODEC_SBC, sbc_caps, sizeof sbc_caps);
}

/* AAC codec information element (6 bytes) -> conf; 0 or an A2DP error code */
static int parse_aac(const uint8_t *v, struct aac_conf *c)
{
	if (!one_bit(v[0])) return ERR_INVALID_OBJECT_TYPE;
	if (!(v[0] & aac_caps[0])) return ERR_NOT_SUPPORTED_OBJECT_TYPE;
	unsigned freq = (unsigned)v[1] << 4 | v[2] >> 4;	/* bit 11 = 8000 ... bit 0 = 96000 */
	if (!freq || (freq & (freq - 1))) return ERR_INVALID_SAMPLING_FREQUENCY;
	if (!(v[1] & aac_caps[1]) && !(v[2] & aac_caps[2] & 0xf0)) return ERR_NOT_SUPPORTED_SAMPLING_FREQUENCY;
	uint8_t ch = v[2] & 0x0c;
	if (!one_bit(ch)) return ERR_INVALID_CHANNELS;
	c->object = v[0];
	for (int i = 0; i < 12; i++)
		if (freq & (0x800u >> i)) c->rate = aac_rates[i];
	c->channels = ch == 0x08 ? 1 : 2;
	c->vbr = v[3] >> 7;
	c->bitrate = (uint32_t)(v[3] & 0x7f) << 16 | (uint32_t)v[4] << 8 | v[5];
	return 0;
}

static void aac_bytes(const struct aac_conf *c, uint8_t v[6])
{
	unsigned freq = 0;
	for (int i = 0; i < 12; i++)
		if (aac_rates[i] == c->rate) freq = 0x800u >> i;
	v[0] = c->object;
	v[1] = (uint8_t)(freq >> 4);
	v[2] = (uint8_t)((freq & 0x0f) << 4 | (c->channels == 1 ? 0x08 : 0x04));
	v[3] = (uint8_t)((c->vbr ? 0x80 : 0) | ((c->bitrate >> 16) & 0x7f));
	v[4] = (uint8_t)(c->bitrate >> 8);
	v[5] = (uint8_t)c->bitrate;
}

/* SET_CONFIGURATION / RECONFIGURE service capabilities -> conf; 0 or (category << 8 | error) */
static int parse_config(const uint8_t *p, size_t n, uint8_t type, struct sbc_conf *c, struct aac_conf *ac, int *delay,
			int reconfigure)
{
	int have_codec = 0, have_transport = 0;
	*delay = 0;
	size_t i = 0;
	while (i < n) {
		if (i + 2 > n || i + 2 + p[i + 1] > n) return ERR_BAD_PAYLOAD_FORMAT;
		uint8_t cat = p[i], len = p[i + 1];
		const uint8_t *v = p + i + 2;
		if (cat == CAT_MEDIA_TRANSPORT) {
			if (len) return CAT_MEDIA_TRANSPORT << 8 | ERR_BAD_PAYLOAD_FORMAT;
			have_transport = 1;
		} else if (cat == CAT_MEDIA_CODEC) {
			if (len < 2) return CAT_MEDIA_CODEC << 8 | ERR_BAD_PAYLOAD_FORMAT;
			if ((v[0] >> 4) != 0) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_CODEC_TYPE;
			if (v[1] != type) return CAT_MEDIA_CODEC << 8 | ERR_NOT_SUPPORTED_CODEC_TYPE;
			if (type == A2DP_CODEC_AAC) {
				if (len != 8) return CAT_MEDIA_CODEC << 8 | ERR_BAD_PAYLOAD_FORMAT;
				int e = parse_aac(v + 2, ac);
				if (e) return CAT_MEDIA_CODEC << 8 | e;
				have_codec = 1;
				i += 2 + len;
				continue;
			}
			if (len != 6) return CAT_MEDIA_CODEC << 8 | ERR_BAD_PAYLOAD_FORMAT;
			c->freq = v[2] & 0xf0;
			c->mode = v[2] & 0x0f;
			c->blocks = v[3] & 0xf0;
			c->subbands = v[3] & 0x0c;
			c->alloc = v[3] & 0x03;
			c->min_bitpool = v[4];
			c->max_bitpool = v[5];
			if (!one_bit(c->freq)) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_SAMPLING_FREQUENCY;
			if (!one_bit(c->mode)) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_CHANNEL_MODE;
			if (!one_bit(c->blocks)) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_BLOCK_LENGTH;
			if (!one_bit(c->subbands)) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_SUBBANDS;
			if (!one_bit(c->alloc)) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_ALLOCATION_METHOD;
			if (c->min_bitpool < SBC_MIN_BITPOOL || c->min_bitpool > c->max_bitpool)
				return CAT_MEDIA_CODEC << 8 | ERR_INVALID_MINIMUM_BITPOOL;
			if (c->max_bitpool > 250) return CAT_MEDIA_CODEC << 8 | ERR_INVALID_MAXIMUM_BITPOOL;
			have_codec = 1;
		} else if (cat == CAT_DELAY_REPORTING && !reconfigure) {
			if (len) return CAT_DELAY_REPORTING << 8 | ERR_BAD_PAYLOAD_FORMAT;
			*delay = 1;
		} else if (cat >= 0x01 && cat <= 0x08)
			return cat << 8 | ERR_INVALID_CAPABILITIES;	/* recovery, protection, ... not offered */
		else
			return cat << 8 | ERR_BAD_SERV_CATEGORY;
		i += 2 + len;
	}
	if (!have_codec || (!reconfigure && !have_transport)) return ERR_INVALID_CAPABILITIES;
	if (reconfigure && have_transport) return CAT_MEDIA_TRANSPORT << 8 | ERR_INVALID_CAPABILITIES;
	return 0;
}

static uint8_t seid_of(const uint8_t *in, size_t n) { return n > 2 ? in[2] >> 2 : 0; }

size_t avdtp_signal(struct avdtp *a, const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
	if (n < 2 || cap < 32) return 0;
	uint8_t label = in[0] >> 4, ptype = (in[0] >> 2) & 3, mtype = in[0] & 3, sig = in[1] & 0x3f;
	if (mtype != MSG_CMD) return 0;	/* we never send commands: ignore stray responses */
	if (ptype != 0) return 0;	/* fragmented commands: none of ours needs them */
	uint8_t seid = seid_of(in, n);
	size_t k;

	switch (sig) {
	case SIG_DISCOVER:
		k = hdr(out, label, MSG_ACCEPT, sig);
		for (uint8_t id = AVDTP_SEID_SBC; id <= AVDTP_SEID_AAC; id++) {
			if (!our_seid(id)) continue;
			out[k++] = (uint8_t)(id << 2 | (a->state != AVDTP_IDLE ? 2 : 0));	/* one stream: all in use */
			out[k++] = 0 << 4 | 1 << 3;	/* audio, sink */
		}
		return k;

	case SIG_GET_CAPABILITIES:
	case SIG_GET_ALL_CAPABILITIES:
		if (n < 3) return reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		if (!our_seid(seid)) return reject(out, label, sig, ERR_BAD_ACP_SEID);
		return seid_caps(out, hdr(out, label, MSG_ACCEPT, sig), seid);

	case SIG_SET_CONFIGURATION: {
		if (n < 4) return reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		k = hdr(out, label, MSG_REJECT, sig);
		if (!our_seid(seid)) { out[k++] = 0; out[k++] = ERR_BAD_ACP_SEID; return k; }
		if (a->state != AVDTP_IDLE) { out[k++] = 0; out[k++] = ERR_SEP_IN_USE; return k; }
		struct sbc_conf c = { 0 };
		struct aac_conf ac = { 0 };
		int delay, e = parse_config(in + 4, n - 4, codec_of(seid), &c, &ac, &delay, 0);
		if (e) { out[k++] = (uint8_t)(e >> 8); out[k++] = (uint8_t)e; return k; }
		a->seid = seid;
		a->codec = codec_of(seid);
		a->conf = c;
		a->aac = ac;
		a->delay_reporting = delay;
		a->int_seid = in[3] >> 2;
		a->state = AVDTP_CONFIGURED;
		return hdr(out, label, MSG_ACCEPT, sig);
	}

	case SIG_RECONFIGURE: {
		if (n < 3) return reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		k = hdr(out, label, MSG_REJECT, sig);
		if (!our_seid(seid)) { out[k++] = 0; out[k++] = ERR_BAD_ACP_SEID; return k; }
		if (a->state != AVDTP_OPEN || seid != a->seid) { out[k++] = 0; out[k++] = ERR_SEP_NOT_IN_USE; return k; }
		struct sbc_conf c = { 0 };
		struct aac_conf ac = { 0 };
		int delay, e = parse_config(in + 3, n - 3, a->codec, &c, &ac, &delay, 1);
		if (e) { out[k++] = (uint8_t)(e >> 8); out[k++] = (uint8_t)e; return k; }
		a->conf = c;
		a->aac = ac;
		return hdr(out, label, MSG_ACCEPT, sig);
	}

	case SIG_GET_CONFIGURATION: {
		if (n < 3) return reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		if (!our_seid(seid)) return reject(out, label, sig, ERR_BAD_ACP_SEID);
		if (a->state == AVDTP_IDLE || seid != a->seid) return reject(out, label, sig, ERR_SEP_NOT_IN_USE);
		if (a->codec == A2DP_CODEC_AAC) {
			uint8_t v[6];
			aac_bytes(&a->aac, v);
			k = caps(out, hdr(out, label, MSG_ACCEPT, sig), A2DP_CODEC_AAC, v, sizeof v);
		} else {
			uint8_t c[4] = { (uint8_t)(a->conf.freq | a->conf.mode),
					 (uint8_t)(a->conf.blocks | a->conf.subbands | a->conf.alloc), a->conf.min_bitpool,
					 a->conf.max_bitpool };
			k = caps(out, hdr(out, label, MSG_ACCEPT, sig), A2DP_CODEC_SBC, c, sizeof c);
		}
		if (a->delay_reporting) { out[k++] = CAT_DELAY_REPORTING; out[k++] = 0; }
		return k;
	}

	case SIG_OPEN:
	case SIG_START:
	case SIG_CLOSE:
	case SIG_SUSPEND:
	case SIG_ABORT: {
		if (n < 3) return sig == SIG_ABORT ? 0 : reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		/* START / SUSPEND carry a SEID list; their reject names the failing SEID */
		int list = sig == SIG_START || sig == SIG_SUSPEND;
		if (!our_seid(seid)) {
			if (sig == SIG_ABORT) return 0;
			k = hdr(out, label, MSG_REJECT, sig);
			if (list) out[k++] = (uint8_t)(seid << 2);
			out[k++] = ERR_BAD_ACP_SEID;
			return k;
		}
		enum avdtp_state need = sig == SIG_OPEN ? AVDTP_CONFIGURED : sig == SIG_START ? AVDTP_OPEN :
					sig == SIG_SUSPEND ? AVDTP_STREAMING : a->state;
		enum avdtp_state st = seid == a->seid ? a->state : AVDTP_IDLE;	/* the other SEP is idle */
		int ok = st == need && st != AVDTP_IDLE;
		if (sig == SIG_CLOSE) ok = st == AVDTP_OPEN || st == AVDTP_STREAMING;
		if (sig == SIG_ABORT) {
			if (seid != a->seid) return hdr(out, label, MSG_ACCEPT, sig);
			ok = 1;
		}
		if (!ok) {
			k = hdr(out, label, MSG_REJECT, sig);
			if (list) out[k++] = (uint8_t)(seid << 2);
			out[k++] = ERR_BAD_STATE;
			return k;
		}
		switch (sig) {
		case SIG_OPEN: a->state = AVDTP_OPEN; a->ev_open = 1; break;
		case SIG_START: a->state = AVDTP_STREAMING; a->ev_start = 1; break;
		case SIG_SUSPEND: a->state = AVDTP_OPEN; a->ev_suspend = 1; break;
		default: a->state = AVDTP_IDLE; a->ev_close = 1; break;
		}
		return hdr(out, label, MSG_ACCEPT, sig);
	}

	case SIG_DELAY_REPORT:
		if (n < 5) return reject(out, label, sig, ERR_BAD_PAYLOAD_FORMAT);
		if (!our_seid(seid)) return reject(out, label, sig, ERR_BAD_ACP_SEID);
		return hdr(out, label, MSG_ACCEPT, sig);

	case SIG_SECURITY_CONTROL:
		return reject(out, label, sig, ERR_NOT_SUPPORTED_COMMAND);

	default:
		/* unknown signal identifier: General Reject (AVDTP 1.3 §8.18) */
		return hdr(out, label, MSG_GENERAL_REJECT, sig);
	}
}

int avdtp_rtp(const uint8_t *p, size_t n, size_t *off, size_t *len, uint16_t *seq)
{
	if (n < 13 || (p[0] >> 6) != 2) return -1;	/* RTP version 2 */
	size_t k = 12 + (size_t)(p[0] & 0x0f) * 4;	/* CSRC list */
	if (p[0] & 0x10) {				/* header extension */
		if (n < k + 4) return -1;
		k += 4 + (size_t)(p[k + 2] << 8 | p[k + 3]) * 4;
	}
	size_t end = n;
	if (p[0] & 0x20) {				/* padding */
		if (!p[n - 1] || p[n - 1] > n - k) return -1;
		end -= p[n - 1];
	}
	if (k >= end) return -1;
	*seq = (uint16_t)(p[2] << 8 | p[3]);
	*off = k;
	*len = end - k;
	return 0;
}

int avdtp_media(const uint8_t *p, size_t n, size_t *off, int *frames, uint16_t *seq)
{
	size_t k, len;
	if (avdtp_rtp(p, n, &k, &len, seq) || len < 2) return -1;
	uint8_t h = p[k];			/* SBC media payload header: F S L RFA count(4) */
	if (h & 0x80) return -1;		/* a fragmented frame: rare, dropped */
	*frames = h & 0x0f;
	*off = k + 1;
	return *frames ? (int)(len - 1) : -1;
}
