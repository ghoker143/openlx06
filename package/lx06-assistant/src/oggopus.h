/* Ogg Opus (the stock prompts and ringtones) -> 48 kHz s16 interleaved, a packet at a time. */
#ifndef LX06_OGGOPUS_H
#define LX06_OGGOPUS_H
#include <stddef.h>
#include <stdint.h>
#include <opus/opus.h>

#define OGGOPUS_FRAMES 5760	/* the longest packet: 120 ms */

struct oggopus {
	uint8_t *data;
	size_t len, pos;	/* pos: the page being read */
	int seg;		/* its next segment */
	size_t body;		/* and where that is */
	int headers;		/* packets to pass over: OpusHead, OpusTags */
	int preskip, skip, channels;	/* skip: what is left of the pre-skip */
	int64_t left;		/* frames until the end of the stream, pre-skip included */
	OpusDecoder *dec;
	uint8_t pkt[65536];
};

/* takes data (malloc'd), also on error; returns -1 if it is not Ogg Opus */
int oggopus_open(struct oggopus *o, uint8_t *data, size_t len);
int oggopus_open_file(struct oggopus *o, const char *path);
/* returns the number of frames written, at most OGGOPUS_FRAMES; 0 at the end */
int oggopus_read(struct oggopus *o, int16_t *pcm);
void oggopus_rewind(struct oggopus *o);
void oggopus_close(struct oggopus *o);
/* a whole (short) file; *pcm is malloc'd */
int oggopus_decode_file(const char *path, int16_t **pcm, size_t *frames, int *channels);
#endif
