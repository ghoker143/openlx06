/* A2DP sink audio path: RTP media packets -> SBC (libsbc) or AAC (fdk-aac, LATM) -> lx06-sound as a live
 * "media" source. */
#pragma once
#include "avdtp.h"
#include <fdk-aac/aacdecoder_lib.h>
#include <sbc/sbc.h>
#include <stddef.h>
#include <stdint.h>

struct a2dp {
	int sound;		/* lx06-sound connection, -1 when not playing */
	uint8_t codec;		/* A2DP_CODEC_SBC / A2DP_CODEC_AAC */
	sbc_t sbc;
	int sbc_ready;
	HANDLE_AACDECODER aac;
	int rate, channels;	/* the format announced to lx06-sound */
	int have_seq;
	uint16_t seq;
	unsigned long frames, dropped, lost;	/* statistics for the log */
	unsigned long bytes;	/* AAC payload, for the average bit rate */
};

void a2dp_init(struct a2dp *s);
/* START: set up the decoder for the configured codec, connect to lx06-sound and announce the format;
 * 0 or -1 (no sound server: audio dropped) */
int a2dp_start(struct a2dp *s, const char *sound_path, const struct avdtp *av);
/* one media channel packet while streaming */
void a2dp_packet(struct a2dp *s, const uint8_t *p, size_t n);
/* the phone was told to play: be what is heard (lx06-sound pauses other media) */
void a2dp_take(struct a2dp *s);
/* s->sound is readable: 1 = another media source took over, the phone should pause */
int a2dp_displaced(struct a2dp *s);
/* SUSPEND / CLOSE / link loss: drop what is queued and release lx06-sound */
void a2dp_stop(struct a2dp *s);
