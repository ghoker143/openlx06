/* AVDTP 1.3 acceptor with two Sink stream end points: SBC (SEID 1, mandatory in A2DP) and MPEG-2/4 AAC LC
 * (SEID 2, optional; iPhones and most Android phones prefer it). One stream at a time.
 * Pure: signalling PDUs in, responses out; the L2CAP sockets (PSM 25) and decoding live in bt.c / a2dp. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AVDTP_PSM 0x0019

enum avdtp_state { AVDTP_IDLE, AVDTP_CONFIGURED, AVDTP_OPEN, AVDTP_STREAMING };

#define AVDTP_SEID_SBC 1
#define AVDTP_SEID_AAC 2
#define A2DP_CODEC_SBC 0x00
#define A2DP_CODEC_AAC 0x02

/* the negotiated SBC configuration (single bits as in the codec information element) */
struct sbc_conf { uint8_t freq, mode, blocks, subbands, alloc, min_bitpool, max_bitpool; };
/* the negotiated AAC configuration: object type bit (0x80 MPEG-2 LC, 0x40 MPEG-4 LC), rate, channels */
struct aac_conf { uint8_t object; int rate, channels, vbr; uint32_t bitrate; };

struct avdtp {
	enum avdtp_state state;
	uint8_t seid;		/* the configured stream end point (valid unless IDLE) */
	uint8_t codec;		/* A2DP_CODEC_SBC / A2DP_CODEC_AAC */
	struct sbc_conf conf;
	struct aac_conf aac;
	uint8_t int_seid;
	int delay_reporting;
	/* set by avdtp_signal for the caller (cleared on read) */
	int ev_open;		/* OPEN accepted: the next AVDTP L2CAP connection is the media channel */
	int ev_start, ev_suspend, ev_close;	/* START / SUSPEND / CLOSE or ABORT accepted */
};

void avdtp_reset(struct avdtp *a);
/* offer the AAC end point (default on); off leaves SBC only */
void avdtp_offer_aac(int on);
/* one signalling packet in; writes the response (0 = none). */
size_t avdtp_signal(struct avdtp *a, const uint8_t *in, size_t n, uint8_t *out, size_t cap);
/* the sampling rate / channel count of a configuration */
int avdtp_rate(const struct sbc_conf *c);
int avdtp_channels(const struct sbc_conf *c);
/* RTP media packet -> SBC frames: returns the payload offset and frame count, -1 for a packet to drop
 * (bad header, fragmented SBC frames). seq gets the RTP sequence number. */
int avdtp_media(const uint8_t *p, size_t n, size_t *off, int *frames, uint16_t *seq);
/* RTP media packet -> payload offset and length (AAC: a LATM AudioMuxElement), -1 for a bad header */
int avdtp_rtp(const uint8_t *p, size_t n, size_t *off, size_t *len, uint16_t *seq);
