/* See oggopus.h. Walks the Ogg pages and decodes the packets after OpusHead and OpusTags; drops the pre-skip and
 * stops at the last granule position. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "oggopus.h"

#define MAX_FILE (16 << 20)

/* the page at pos: returns its size, or 0 if there is no complete one */
static size_t page(const struct oggopus *o, size_t pos)
{
	if (pos + 27 > o->len || memcmp(o->data + pos, "OggS", 4)) return 0;
	size_t nseg = o->data[pos + 26], n = 27 + nseg;
	if (pos + n > o->len) return 0;
	for (size_t i = 0; i < nseg; i++) n += o->data[pos + 27 + i];
	return pos + n <= o->len ? n : 0;
}

/* the next packet into o->pkt; returns its length, -1 at the end */
static int packet(struct oggopus *o)
{
	size_t n = 0, size;
	while ((size = page(o, o->pos))) {
		const uint8_t *p = o->data + o->pos;
		if (!o->seg) o->body = o->pos + 27 + p[26];
		while (o->seg < p[26]) {
			size_t l = p[27 + o->seg++];
			if (n + l > sizeof o->pkt) return -1;
			memcpy(o->pkt + n, o->data + o->body, l);
			n += l;
			o->body += l;
			if (l < 255) return (int)n;
		}
		o->pos += size;
		o->seg = 0;
	}
	return -1;
}

void oggopus_rewind(struct oggopus *o)
{
	size_t last = 0;
	o->pos = 0;
	o->seg = 0;
	o->headers = 2;
	o->skip = o->preskip;
	for (size_t p = 0, n; (n = page(o, p)); p += n) last = p;
	uint64_t granule = 0;
	for (int k = 0; k < 6; k++) granule |= (uint64_t)o->data[last + 6 + k] << (8 * k);
	o->left = granule > (uint64_t)o->preskip ? (int64_t)granule : INT64_MAX;
	if (o->dec) opus_decoder_ctl(o->dec, OPUS_RESET_STATE);
}

int oggopus_open(struct oggopus *o, uint8_t *data, size_t len)
{
	int err;
	memset(o, 0, offsetof(struct oggopus, pkt));
	o->data = data;
	o->len = len;
	int n = packet(o);
	if (n < 19 || memcmp(o->pkt, "OpusHead", 8)) goto bad;
	o->channels = o->pkt[9] > 1 ? 2 : 1;
	o->preskip = o->pkt[10] | o->pkt[11] << 8;
	if (!(o->dec = opus_decoder_create(48000, o->channels, &err))) goto bad;
	oggopus_rewind(o);
	return 0;
bad:
	oggopus_close(o);
	return -1;
}

int oggopus_open_file(struct oggopus *o, const char *path)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data = NULL;
	long n = -1;
	int ok = f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && n <= MAX_FILE && !fseek(f, 0, SEEK_SET) &&
		 (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, f) == (size_t)n;
	if (f) fclose(f);
	if (!ok) {
		free(data);
		memset(o, 0, offsetof(struct oggopus, pkt));
		return -1;
	}
	return oggopus_open(o, data, (size_t)n);
}

int oggopus_read(struct oggopus *o, int16_t *pcm)
{
	for (int n; o->left > 0 && (n = packet(o)) >= 0;) {
		if (o->headers) { o->headers--; continue; }
		int frames = opus_decode(o->dec, o->pkt, n, pcm, OGGOPUS_FRAMES, 0);
		if (frames <= 0) continue;
		if (frames > o->left) frames = (int)o->left;
		o->left -= frames;
		if (o->skip) {
			int k = o->skip < frames ? o->skip : frames;
			o->skip -= k;
			frames -= k;
			memmove(pcm, pcm + k * o->channels, (size_t)frames * 2 * (size_t)o->channels);
		}
		if (frames) return frames;
	}
	return 0;
}

void oggopus_close(struct oggopus *o)
{
	if (o->dec) opus_decoder_destroy(o->dec);
	free(o->data);
	o->dec = NULL;
	o->data = NULL;
	o->len = 0;
}

int oggopus_decode_file(const char *path, int16_t **out, size_t *out_frames, int *channels)
{
	static struct oggopus o;
	int16_t *pcm = NULL;
	size_t cap = 0, frames = 0;
	if (oggopus_open_file(&o, path)) return -1;
	for (;;) {
		if (frames + OGGOPUS_FRAMES > cap) {
			int16_t *q = realloc(pcm, (cap = cap * 2 + 48000) * 2 * (size_t)o.channels);
			if (!q) { frames = 0; break; }
			pcm = q;
		}
		int k = oggopus_read(&o, pcm + frames * (size_t)o.channels);
		if (!k) break;
		frames += (size_t)k;
	}
	*channels = o.channels;
	oggopus_close(&o);
	if (!frames) { free(pcm); return -1; }
	*out = realloc(pcm, frames * 2 * (size_t)*channels) ?: pcm;
	*out_frames = frames;
	return 0;
}
