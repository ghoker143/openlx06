/* The phone's clock drives the stream; lx06-sound pre-buffers live sources (40 ms) and trims their
 * resampling to its DAC clock, so here packets are only decoded and passed on. A full sound buffer means
 * the PCM is late: it is dropped (MSG_DONTWAIT) rather than queued behind. */
#define _GNU_SOURCE
#include "a2dp.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

void a2dp_init(struct a2dp *s)
{
	memset(s, 0, sizeof *s);
	s->sound = -1;
}

static int send_pkt(struct a2dp *s, const void *p, size_t n)
{
	if (s->sound < 0) return -1;
	ssize_t r = send(s->sound, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
	if (r == (ssize_t)n) return 0;
	if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { s->dropped++; return 0; }
	fprintf(stderr, "bt: lx06-sound connection lost (%s)\n", r < 0 ? strerror(errno) : "short write");
	close(s->sound);
	s->sound = -1;
	return -1;
}

static int send_format(struct a2dp *s)
{
	uint8_t f[6] = { 'F', (uint8_t)s->rate, (uint8_t)(s->rate >> 8), (uint8_t)(s->rate >> 16),
			 (uint8_t)(s->rate >> 24), (uint8_t)s->channels };
	return send_pkt(s, f, sizeof f);
}

int a2dp_start(struct a2dp *s, const char *sound_path, const struct avdtp *av)
{
	a2dp_stop(s);
	s->codec = av->codec;
	if (s->codec == A2DP_CODEC_AAC) {
		/* A2DP carries AAC in LATM with the StreamMuxConfig in band (muxConfigPresent = 1) */
		s->aac = aacDecoder_Open(TT_MP4_LATM_MCP1, 1);
		if (!s->aac) return -1;
		s->rate = av->aac.rate;
		s->channels = av->aac.channels;
	} else {
		if (sbc_init(&s->sbc, 0)) return -1;
		s->sbc.endian = SBC_LE;
		s->sbc_ready = 1;
		s->rate = avdtp_rate(&av->conf);
		s->channels = avdtp_channels(&av->conf);
	}
	s->have_seq = 0;
	s->frames = s->dropped = s->lost = s->bytes = 0;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", sound_path);
	s->sound = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (s->sound < 0 || connect(s->sound, (struct sockaddr *)&a, sizeof a)) {
		fprintf(stderr, "bt: %s: %s, audio dropped\n", sound_path, strerror(errno));
		if (s->sound >= 0) close(s->sound);
		s->sound = -1;
		return -1;
	}
	static const char h[] = "H{\"class\":\"media\",\"name\":\"bluetooth\",\"live\":true}";
	if (send_pkt(s, h, sizeof h - 1) || send_format(s)) return -1;
	if (s->codec == A2DP_CODEC_AAC)
		fprintf(stderr, "bt: streaming AAC %s LC %d Hz x%d, %s, max %u kbit/s\n",
			av->aac.object == 0x80 ? "MPEG-2" : "MPEG-4", s->rate, s->channels, av->aac.vbr ? "VBR" : "CBR",
			(unsigned)(av->aac.bitrate / 1000));
	else
		fprintf(stderr, "bt: streaming SBC %d Hz x%d, bitpool %d-%d\n", s->rate, s->channels, av->conf.min_bitpool,
			av->conf.max_bitpool);
	return 0;
}

static int track_seq(struct a2dp *s, uint16_t seq)
{
	int gap = s->have_seq && seq != (uint16_t)(s->seq + 1);
	if (gap) s->lost += (uint16_t)(seq - s->seq - 1);
	s->seq = seq;
	s->have_seq = 1;
	return gap;
}

/* AAC: the payload is a LATM AudioMuxElement (a phone may split a large one over packets: the decoder's
 * transport layer reassembles); decode every complete access unit. After a loss, start clean. */
static void aac_packet(struct a2dp *s, const uint8_t *p, size_t n)
{
	size_t off, len;
	uint16_t seq;
	if (avdtp_rtp(p, n, &off, &len, &seq) || !s->aac) { s->dropped++; return; }
	if (track_seq(s, seq)) aacDecoder_SetParam(s->aac, AAC_TPDEC_CLEAR_BUFFER, 1);
	s->bytes += len;
	UCHAR *in = (UCHAR *)(p + off);
	UINT size = (UINT)len, valid = (UINT)len;
	static INT_PCM pcm[2048 * 8];
	static uint8_t out[1 + 2048 * 2 * 2];
	while (valid) {
		UINT before = valid;
		if (aacDecoder_Fill(s->aac, &in, &size, &valid) != AAC_DEC_OK) { s->dropped++; return; }
		in += before - valid;
		size = valid;
		for (;;) {
			AAC_DECODER_ERROR e = aacDecoder_DecodeFrame(s->aac, pcm, (INT)(sizeof pcm / sizeof pcm[0]), 0);
			if (e == AAC_DEC_NOT_ENOUGH_BITS) break;
			if (e != AAC_DEC_OK) { s->dropped++; if (IS_DECODE_ERROR(e)) continue; break; }
			CStreamInfo *info = aacDecoder_GetStreamInfo(s->aac);
			if (!info || info->numChannels < 1 || info->numChannels > 2 || info->frameSize <= 0) { s->dropped++; continue; }
			if (info->sampleRate != s->rate || info->numChannels != s->channels) {
				s->rate = info->sampleRate;
				s->channels = info->numChannels;
				if (send_format(s)) return;
			}
			size_t bytes = (size_t)info->frameSize * (size_t)info->numChannels * 2;
			if (bytes > sizeof out - 1) { s->dropped++; continue; }
			out[0] = 'P';
			memcpy(out + 1, pcm, bytes);
			s->frames++;
			if (send_pkt(s, out, 1 + bytes)) return;
		}
		if (valid == before) break;	/* the decoder's input buffer is full: the rest is lost */
	}
}

void a2dp_packet(struct a2dp *s, const uint8_t *p, size_t n)
{
	if (s->codec == A2DP_CODEC_AAC) { aac_packet(s, p, n); return; }
	size_t off;
	int frames;
	uint16_t seq;
	int len = avdtp_media(p, n, &off, &frames, &seq);
	if (len <= 0 || !s->sbc_ready) { s->dropped++; return; }
	track_seq(s, seq);
	/* 'P' + decoded PCM; one packet holds a few SBC frames (128 samples x2 each), well under 100 ms */
	static uint8_t out[1 + 16 * 128 * 2 * 2 * 4];
	size_t k = 1;
	out[0] = 'P';
	const uint8_t *in = p + off;
	size_t left = (size_t)len;
	while (frames-- > 0 && left) {
		size_t written = 0;
		ssize_t used = sbc_decode(&s->sbc, in, left, out + k, sizeof out - k, &written);
		if (used <= 0) { s->dropped++; break; }
		in += used;
		left -= (size_t)used;
		k += written;
		s->frames++;
		if (sizeof out - k < 4096) break;
	}
	if (k > 1) send_pkt(s, out, k);
}

void a2dp_take(struct a2dp *s) { send_pkt(s, "R", 1); }

int a2dp_displaced(struct a2dp *s)
{
	char b[8];
	ssize_t r = recv(s->sound, b, sizeof b, MSG_DONTWAIT);
	if (r > 0) return b[0] == 'X';
	if (r < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
	fprintf(stderr, "bt: lx06-sound connection lost\n");
	close(s->sound);
	s->sound = -1;
	return 0;
}

void a2dp_stop(struct a2dp *s)
{
	if (s->sound >= 0) {
		static const uint8_t drop[] = { 'S' };	/* do not play out stale audio */
		send(s->sound, drop, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
		close(s->sound);
		s->sound = -1;
		if (s->codec == A2DP_CODEC_AAC)
			fprintf(stderr, "bt: stream stopped (AAC: %lu frames, %lu dropped, %lu lost packets, %lu kbit/s)\n",
				s->frames, s->dropped, s->lost,
				s->frames && s->rate ? s->bytes * 8 * (unsigned long)s->rate / (s->frames * 1024) / 1000 : 0);
		else
			fprintf(stderr, "bt: stream stopped (%lu frames, %lu dropped, %lu lost packets, bitpool %d)\n",
				s->frames, s->dropped, s->lost, s->sbc_ready ? (int)s->sbc.bitpool : 0);
	}
	if (s->sbc_ready) sbc_finish(&s->sbc);
	s->sbc_ready = 0;
	if (s->aac) aacDecoder_Close(s->aac);
	s->aac = NULL;
}
