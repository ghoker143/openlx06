#define _GNU_SOURCE
#include "media_player.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <mpg123.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_PCM_PAYLOAD (192000 / 10 * 2 * 2)

struct media_player {
	char sock[108];
	pthread_mutex_t mu;
	pthread_cond_t cond;
	struct media_status st;
	uint32_t base_ms;
	char uri[513];
	char auth[1100];
	char token[513];
	int running;		/* pthread exists (joinable) */
	int thread_done;	/* worker about to exit */
	int abort_flag;
	int paused;
	int exit_code;
	int notify[2];
	pthread_t th;
};

struct wav_info {
	uint32_t rate;
	int ch, width;		/* bytes per sample */
	size_t data;		/* where the samples start */
	uint64_t size;		/* length of the samples, UINT64_MAX when not stated */
};

struct stream {
	struct media_player *m;
	int snd;
	int rate, ch, format_sent, started, paused_sent, failed, played_out;
	uint64_t frames;
	uint32_t base_ms;
	uint64_t seek_offset;
	int seek_offset_set;
	long http_status;
	uint64_t skip_bytes;
	mpg123_handle *dec;
	enum { KIND_UNKNOWN, KIND_MP3, KIND_WAV } kind;
	struct wav_info wav;
	uint64_t wav_left;	/* bytes of the data chunk still to come */
	unsigned char head[4096];	/* the start of the file until its kind is known */
	size_t head_len;
	unsigned char part[8];	/* a sample frame split between two reads */
	size_t part_len;
	unsigned char *pkt;
	size_t pkt_cap;
};

static void wake_main(struct media_player *m)
{
	char c = 'm';
	if (write(m->notify[1], &c, 1) < 0) { /* pipe full means a wakeup is pending */ }
}

static int is_aborted(struct media_player *m)
{
	pthread_mutex_lock(&m->mu);
	int a = m->abort_flag;
	pthread_mutex_unlock(&m->mu);
	return a;
}

static uint32_t position_ms(uint64_t frames, int rate)
{
	if (rate <= 0) return 0;
	uint64_t ms = frames / (uint64_t)rate * 1000 + frames % (uint64_t)rate * 1000 / (uint64_t)rate;
	return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

/* Nonblocking send with abort/poll handling; PAUSED is handled around chunks. */
static int send_raw(struct stream *s, const void *buf, size_t len)
{
	struct media_player *m = s->m;
	const uint8_t *p = buf;
	while (len) {
		if (is_aborted(m)) return -1;
		ssize_t r = send(s->snd, p, len, MSG_NOSIGNAL);
		if (r > 0) { p += r; len -= (size_t)r; continue; }
		if (r < 0 && errno == EINTR) continue;
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = { .fd = s->snd, .events = POLLOUT };
			if (poll(&pfd, 1, 50) > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
			continue;
		}
		return -1;
	}
	return 0;
}

static int send_ctl(struct stream *s, char type)
{
	return send_raw(s, &type, 1);
}

/* what lx06-sound has to say; 1: another media source took over */
static int hear(struct stream *s)
{
	uint8_t d[8];
	ssize_t n;
	int displaced = 0;
	while ((n = recv(s->snd, d, sizeof d, MSG_DONTWAIT)) > 0) {
		if (d[0] == 'X') displaced = 1;
		else if (d[0] == 'D') s->played_out = 1;
	}
	if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) s->failed = 1;
	return displaced;
}

/* Another one plays: pause, until somebody resumes us. */
static void yield_to_other(struct stream *s)
{
	struct media_player *m = s->m;
	if (!hear(s)) return;
	pthread_mutex_lock(&m->mu);
	if (!m->abort_flag && !m->paused) {
		m->paused = 1;
		m->st.state = MEDIA_PAUSED;
		wake_main(m);
	}
	pthread_mutex_unlock(&m->mu);
}

/* Keep the sound connection alive and paused: 'Z' stops the mixer at once and
 * queued PCM is retained; resuming sends 'R' and continues at the same point. */
static int apply_pause(struct stream *s)
{
	struct media_player *m = s->m;
	pthread_mutex_lock(&m->mu);
	while (m->paused && !m->abort_flag && !s->failed) {
		if (!s->paused_sent) {
			pthread_mutex_unlock(&m->mu);
			if (send_ctl(s, 'Z')) s->failed = 1;
			pthread_mutex_lock(&m->mu);
			s->paused_sent = 1;
			continue;
		}
		pthread_cond_wait(&m->cond, &m->mu);
	}
	int aborted = m->abort_flag;
	int resume = !aborted && !s->failed && s->paused_sent && !m->paused;
	if (resume) s->paused_sent = 0;
	pthread_mutex_unlock(&m->mu);
	if (resume) {
		hear(s);	/* from before the pause: 'R' takes over again */
		if (!s->failed && send_ctl(s, 'R')) s->failed = 1;
	}
	return aborted || s->failed ? -1 : 0;
}

static int send_pcm(struct stream *s, const unsigned char *data, size_t len)
{
	struct media_player *m = s->m;
	if (!s->rate || (s->ch != 1 && s->ch != 2)) return -1;
	if (!s->format_sent) {
		uint8_t f[6] = { 'F' };
		uint32_t rate = (uint32_t)s->rate;
		memcpy(f + 1, &rate, 4);
		f[5] = (uint8_t)s->ch;
		if (send_raw(s, f, sizeof f)) return -1;
		s->format_sent = 1;
	}
	size_t frame = 2 * (size_t)s->ch;
	size_t limit = ((size_t)s->rate / 10) * frame;
	if (!limit || limit + 1 > s->pkt_cap || limit > MAX_PCM_PAYLOAD) return -1;
	while (len) {
		yield_to_other(s);
		if (apply_pause(s)) return -1;
		size_t n = len < limit ? len : limit;
		n -= n % frame;
		if (!n) break;
		s->pkt[0] = 'P';
		memcpy(s->pkt + 1, data, n);
		if (send_raw(s, s->pkt, 1 + n)) return -1;
		s->frames += n / frame;
		data += n;
		len -= n;
		uint32_t ms = position_ms(s->frames, s->rate) + s->base_ms;
		pthread_mutex_lock(&m->mu);
		if (!m->abort_flag && m->st.state != MEDIA_IDLE)
			m->st.position_ms = ms;
		int changed = 0;
		if (!s->started) {
			s->started = 1;
			if (m->st.state == MEDIA_LOADING) {
				m->st.state = MEDIA_PLAYING;
				changed = 1;
			}
		}
		if (changed) wake_main(m);
		pthread_mutex_unlock(&m->mu);
	}
	return 0;
}

static size_t header_cb(char *ptr, size_t size, size_t nmemb, void *ctx)
{
	struct stream *s = ctx;
	size_t total = size * nmemb;
	if (total >= 8 && !memcmp(ptr, "HTTP/", 5)) {
		char *p = memchr(ptr, ' ', total);
		if (p) {
			p++;
			size_t rem = total - (size_t)(p - ptr);
			long code = 0;
			int digits = 0;
			while (rem-- && *p >= '0' && *p <= '9') {
				code = code * 10 + (*p++ - '0');
				digits++;
			}
			if (digits) s->http_status = code;
		}
	}
	return total;
}

static int set_format(struct stream *s, long rate, int ch)
{
	if (rate < 4000 || rate > 192000 || (ch != 1 && ch != 2)) return -1;
	if ((int)rate == s->rate && ch == s->ch) return 0;
	size_t limit = ((size_t)rate / 10) * (size_t)ch * 2;
	if (limit > MAX_PCM_PAYLOAD) return -1;
	if (s->pkt_cap < limit + 1) {
		unsigned char *q = realloc(s->pkt, limit + 1);
		if (!q) return -1;
		s->pkt = q;
		s->pkt_cap = limit + 1;
	}
	s->rate = (int)rate;
	s->ch = ch;
	s->format_sent = 0;
	return 0;
}

/* Play everything the decoder has ready. */
static int decode_mp3(struct stream *s)
{
	for (;;) {
		unsigned char pcm[8192];
		size_t got = 0;
		int rc = mpg123_read(s->dec, pcm, sizeof pcm, &got);
		if (rc == MPG123_NEW_FORMAT || (got && !s->ch)) {
			long rate;
			int ch, enc;
			if (mpg123_getformat(s->dec, &rate, &ch, &enc) != MPG123_OK ||
			    enc != MPG123_ENC_SIGNED_16 || set_format(s, rate, ch))
				return -1;
		}
		if (got && send_pcm(s, pcm, got)) return -1;
		if (rc == MPG123_NEED_MORE || rc == MPG123_DONE) return 0;
		if (rc != MPG123_OK && rc != MPG123_NEW_FORMAT) return -1;
	}
}

static uint32_t le32(const unsigned char *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int is_wav(const unsigned char *p, size_t len)
{
	return len >= 12 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "WAVE", 4);
}

/* 1: read up to the samples; 0: needs more of the file; -1: not playable. */
static int wav_header(const unsigned char *p, size_t len, struct wav_info *out)
{
	struct wav_info w = { 0 };
	for (size_t at = 12; at + 8 <= len;) {
		uint32_t size = le32(p + at + 4);
		const unsigned char *body = p + at + 8;
		if (!memcmp(p + at, "data", 4)) {
			if (!w.rate) return -1;
			w.data = at + 8;
			w.size = size && size != 0xffffffffu ? size : UINT64_MAX;
			*out = w;
			return 1;
		}
		if (size > 65536) return -1;
		if (!memcmp(p + at, "fmt ", 4)) {
			if (size < 16) return -1;
			if (at + 8 + 16 > len) return 0;
			int tag = body[0] | body[1] << 8, bits = body[14] | body[15] << 8;
			w.ch = body[2] | body[3] << 8;
			w.rate = le32(body + 4);
			w.width = bits / 8;
			/* PCM, also in the extensible form 24-bit files use */
			if ((tag != 1 && tag != 0xfffe) || (bits != 16 && bits != 24 && bits != 32) ||
			    (w.ch != 1 && w.ch != 2) || w.rate < 4000 || w.rate > 192000)
				return -1;
		}
		at += 8 + (size_t)size + (size & 1);
	}
	return 0;
}

/* The mixer takes 16 bits: the upper two bytes of each little-endian sample. */
static int play_wav(struct stream *s, const unsigned char *data, size_t n)
{
	size_t width = (size_t)s->wav.width, frame = width * (size_t)s->wav.ch;
	if (n > s->wav_left) n = (size_t)s->wav_left;
	if (s->wav_left != UINT64_MAX) s->wav_left -= n;
	while (n) {
		unsigned char pcm[8192];
		size_t out = 0;
		while (n && out + 4 <= sizeof pcm) {
			size_t take = frame - s->part_len;
			if (take > n) take = n;
			memcpy(s->part + s->part_len, data, take);
			s->part_len += take;
			data += take;
			n -= take;
			if (s->part_len < frame) break;
			for (size_t c = 0; c < frame; c += width) {
				pcm[out++] = s->part[c + width - 2];
				pcm[out++] = s->part[c + width - 1];
			}
			s->part_len = 0;
		}
		if (out && send_pcm(s, pcm, out)) return -1;
	}
	return 0;
}

static int start_wav(struct stream *s, uint64_t skipped)
{
	s->kind = KIND_WAV;
	s->wav_left = s->wav.size == UINT64_MAX ? UINT64_MAX :
		      s->wav.size > skipped ? s->wav.size - skipped : 0;
	return set_format(s, (long)s->wav.rate, s->wav.ch);
}

static int play_bytes(struct stream *s, const unsigned char *data, size_t n)
{
	if (s->kind == KIND_WAV) return play_wav(s, data, n);
	if (s->kind == KIND_MP3)
		return mpg123_feed(s->dec, data, n) == MPG123_OK ? decode_mp3(s) : -1;
	/* The decoder would find "frames" in any other data and play them as noise. */
	size_t take = sizeof s->head - s->head_len;
	if (take > n) take = n;
	memcpy(s->head + s->head_len, data, take);
	s->head_len += take;
	if (s->head_len < 12) return 0;
	size_t from = 0;
	if (is_wav(s->head, s->head_len)) {
		int rc = wav_header(s->head, s->head_len, &s->wav);
		if (rc < 0 || (!rc && s->head_len == sizeof s->head)) return -1;
		if (!rc) return 0;
		if (start_wav(s, 0)) return -1;
		from = s->wav.data;
	} else if (!memcmp(s->head, "fLaC", 4)) {
		return -1;
	} else {
		s->kind = KIND_MP3;
	}
	if (play_bytes(s, s->head + from, s->head_len - from)) return -1;
	return n > take ? play_bytes(s, data + take, n - take) : 0;
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ctx)
{
	struct stream *s = ctx;
	size_t total = size * nmemb;
	if (!total) return 0;
	if (is_aborted(s->m)) { s->failed = 1; return 0; }
	const unsigned char *data = (const unsigned char *)ptr;
	size_t n = total;
	/* Some servers ignore Range and return 200 with the full entity. Discard
	 * the requested byte prefix so seek still starts at the computed offset. */
	if (s->http_status == 200 && s->skip_bytes) {
		size_t drop = n < s->skip_bytes ? n : (size_t)s->skip_bytes;
		s->skip_bytes -= drop;
		data += drop;
		n -= drop;
	}
	if (n && play_bytes(s, data, n)) s->failed = 1;
	return s->failed ? 0 : total;
}

static int xfer_cb(void *ctx, curl_off_t dl_total, curl_off_t dl_now, curl_off_t ul_total, curl_off_t ul_now)
{
	(void)dl_total; (void)dl_now; (void)ul_total; (void)ul_now;
	struct stream *s = ctx;
	return is_aborted(s->m) ? 1 : 0;
}

/* A small initial byte range is enough to read the MPEG frame header and
 * ID3v2 prefix. Seek offsets are derived from the real bitrate instead of a
 * hard-coded bytes-per-millisecond guess. */
struct mp3_info {
	uint32_t bitrate, rate, samples, frame_len;
	size_t id3;
	size_t frame_pos;
};

struct mp3_vbr {
	uint64_t frames, bytes;
};

static int mp3_header(const unsigned char *p, struct mp3_info *out)
{
	uint32_t h = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		     ((uint32_t)p[2] << 8) | p[3];
	if ((h & 0xffe00000u) != 0xffe00000u) return 0;
	int ver = (int)((h >> 19) & 3);
	int layer = (int)((h >> 17) & 3);
	if (ver == 1 || layer != 1) return 0; /* Layer III only */
	int bi = (int)((h >> 12) & 15), ri = (int)((h >> 10) & 3);
	if (!bi || bi == 15 || ri == 3) return 0;
	static const uint16_t br1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 };
	static const uint16_t br2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 };
	uint32_t rate = ver == 3 ? (ri == 0 ? 44100 : ri == 1 ? 48000 : 32000) :
			ver == 2 ? (ri == 0 ? 22050 : ri == 1 ? 24000 : 16000) :
				   (ri == 0 ? 11025 : ri == 1 ? 12000 : 8000);
	uint32_t bitrate = (uint32_t)(ver == 3 ? br1[bi] : br2[bi]) * 1000;
	uint32_t samples = ver == 3 ? 1152 : 576;
	uint32_t len = (uint32_t)(ver == 3 ? 144 : 72) * bitrate / rate + ((h >> 9) & 1);
	if (len < 4) return 0;
	out->bitrate = bitrate;
	out->rate = rate;
	out->samples = samples;
	out->frame_len = len;
	return 1;
}

static int mp3_find_header(const unsigned char *buf, size_t len, struct mp3_info *out)
{
	size_t off = 0;
	if (len >= 10 && !memcmp(buf, "ID3", 3)) {
		size_t tag = ((size_t)(buf[6] & 0x7f) << 21) | ((size_t)(buf[7] & 0x7f) << 14) |
			     ((size_t)(buf[8] & 0x7f) << 7) | (size_t)(buf[9] & 0x7f);
		off = 10 + tag + ((buf[5] & 0x10) ? 10 : 0);
		if (off >= len) return 0;
	}
	for (size_t i = off; i + 4 <= len; i++) {
		struct mp3_info cand;
		if (!mp3_header(buf + i, &cand)) continue;
		if (i + cand.frame_len + 4 <= len) {
			struct mp3_info next;
			/* VBR frame bitrates vary; the sample rate and frame timing must not. */
			if (!mp3_header(buf + i + cand.frame_len, &next) ||
			    next.rate != cand.rate || next.samples != cand.samples)
				continue;
		}
		cand.id3 = off;
		cand.frame_pos = i;
		*out = cand;
		return 1;
	}
	return 0;
}

static uint32_t be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

/* Read Xing/Info or VBRI average-byte metadata from the first MPEG frame. The
 * fields count bytes from the first audio frame (after ID3v2). */
static int mp3_find_vbr(const unsigned char *buf, size_t len, const struct mp3_info *info,
			struct mp3_vbr *out)
{
	if (info->frame_pos + 4 > len) return 0;
	uint32_t h = ((uint32_t)buf[info->frame_pos] << 24) |
		     ((uint32_t)buf[info->frame_pos + 1] << 16) |
		     ((uint32_t)buf[info->frame_pos + 2] << 8) |
		     buf[info->frame_pos + 3];
	int ver = (int)((h >> 19) & 3);
	int mono = ((h >> 6) & 3) == 3;
	int crc = ((h >> 16) & 1) ? 0 : 2;
	int side = ver == 3 ? (mono ? 17 : 32) : (mono ? 9 : 17);
	size_t xing = info->frame_pos + 4 + (size_t)crc + (size_t)side;
	if (xing + 16 <= len &&
	    (!memcmp(buf + xing, "Xing", 4) || !memcmp(buf + xing, "Info", 4))) {
		uint32_t flags = be32(buf + xing + 4);
		uint64_t frames = 0, bytes = 0;
		size_t p = xing + 8;
		if (flags & 1) {
			if (p + 4 > len) return 0;
			frames = be32(buf + p);
			p += 4;
		}
		if (flags & 2) {
			if (p + 4 > len) return 0;
			bytes = be32(buf + p);
		}
		if (frames && bytes) {
			out->frames = frames;
			out->bytes = bytes;
			return 1;
		}
	}
	size_t vbri = info->frame_pos + 36;
	if (vbri + 18 <= len && !memcmp(buf + vbri, "VBRI", 4)) {
		uint64_t bytes = be32(buf + vbri + 10);
		uint64_t frames = be32(buf + vbri + 14);
		if (frames && bytes) {
			out->frames = frames;
			out->bytes = bytes;
			return 1;
		}
	}
	return 0;
}

struct probe_buf { unsigned char data[16384]; size_t len; };

static size_t probe_write_cb(char *ptr, size_t size, size_t nmemb, void *ctx)
{
	struct probe_buf *b = ctx;
	size_t n = size * nmemb, room = sizeof b->data - b->len;
	if (n > room) n = room;
	if (n) memcpy(b->data + b->len, ptr, n);
	b->len += n;
	return n < size * nmemb ? 0 : n;
}

static CURLU *media_url(struct media_player *m)
{
	CURLU *url = curl_url();
	if (!url || curl_url_set(url, CURLUPART_URL, m->uri, CURLU_DISALLOW_USER)) {
		curl_url_cleanup(url);
		return NULL;
	}
	static const char origin[] = "https://resource.ai.xiaomi.com/";
	if (m->auth[0] && !strncmp(m->uri, origin, sizeof origin - 1)) {
		char q[1120];
		snprintf(q, sizeof q, "auth=%s", m->auth);
		if (curl_url_set(url, CURLUPART_QUERY, q, CURLU_APPENDQUERY | CURLU_URLENCODE)) {
			curl_url_cleanup(url);
			return NULL;
		}
		if (m->token[0]) {
			char *param = curl_maprintf("token=%s", m->token);
			int failed = !param || curl_url_set(url, CURLUPART_QUERY, param,
							    CURLU_APPENDQUERY | CURLU_URLENCODE);
			curl_free(param);
			if (failed) {
				curl_url_cleanup(url);
				return NULL;
			}
		}
	}
	return url;
}

static void seek_to(struct stream *s, uint64_t offset, uint32_t aligned)
{
	struct media_player *m = s->m;
	s->base_ms = aligned;
	s->seek_offset = offset;
	s->seek_offset_set = 1;
	pthread_mutex_lock(&m->mu);
	if (!m->abort_flag && m->st.state == MEDIA_LOADING) m->st.position_ms = aligned;
	pthread_mutex_unlock(&m->mu);
}

static void media_probe_seek(struct media_player *m, struct stream *s)
{
	if (!m->base_ms) return;
	CURL *c = curl_easy_init();
	if (!c) return;
	struct probe_buf pb;
	memset(&pb, 0, sizeof pb);
	CURLU *url = media_url(m);
	if (!url) { curl_easy_cleanup(c); return; }
	curl_easy_setopt(c, CURLOPT_CURLU, url);
	curl_easy_setopt(c, CURLOPT_RANGE, "0-8191");
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https,http");
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 512L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 3L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "lx06-assistant-media/1");
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, probe_write_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &pb);
	curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer_cb);
	curl_easy_setopt(c, CURLOPT_XFERINFODATA, s);
	curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
	(void)curl_easy_perform(c); /* capped by probe_write_cb or Range response */
	curl_easy_cleanup(c);
	curl_url_cleanup(url);
	if (is_aborted(m)) return;
	if (is_wav(pb.data, pb.len)) {
		if (wav_header(pb.data, pb.len, &s->wav) != 1) { s->failed = 1; return; }
		uint64_t frame = (uint64_t)m->base_ms * s->wav.rate / 1000;
		uint64_t skip = frame * (uint64_t)(s->wav.width * s->wav.ch);
		if (start_wav(s, skip)) { s->failed = 1; return; }
		seek_to(s, s->wav.data + skip, m->base_ms);
		return;
	}
	/* From the middle of a file its kind can no longer be told. */
	s->kind = KIND_MP3;
	struct mp3_info info;
	if (!mp3_find_header(pb.data, pb.len, &info)) return;
	struct mp3_vbr vbr;
	uint64_t offset;
	uint32_t aligned = m->base_ms;
	if (mp3_find_vbr(pb.data, pb.len, &info, &vbr)) {
		unsigned __int128 num = (unsigned __int128)vbr.bytes * m->base_ms * info.rate;
		uint64_t den = vbr.frames * (uint64_t)info.samples * 1000ULL;
		uint64_t audio_bytes = den ? (uint64_t)(num / den) : 0;
		if (audio_bytes > vbr.bytes) audio_bytes = vbr.bytes;
		offset = info.id3 + audio_bytes;
	} else {
		uint64_t frame = (uint64_t)m->base_ms * info.rate /
				 ((uint64_t)info.samples * 1000ULL);
		offset = info.id3 + frame * info.frame_len;
		aligned = (uint32_t)(frame * info.samples * 1000ULL / info.rate);
	}
	seek_to(s, offset, aligned);
}

static int sound_connect(struct stream *s)
{
	struct media_player *m = s->m;
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(m->sock) >= sizeof a.sun_path) { close(fd); return -1; }
	snprintf(a.sun_path, sizeof a.sun_path, "%s", m->sock);
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	s->snd = fd;
	char h[128];
	int n = snprintf(h, sizeof h, "H{\"class\":\"media\",\"name\":\"assistant-media\"}");
	if (n <= 0 || (size_t)n >= sizeof h || send_raw(s, h, (size_t)n)) {
		close(fd);
		s->snd = -1;
		return -1;
	}
	return 0;
}

static void *worker(void *arg)
{
	struct media_player *m = arg;
	struct stream s = { .m = m, .snd = -1, .base_ms = m->base_ms };
	int failed = 0;
	if (!m->uri[0] || sound_connect(&s)) failed = 1;
	if (!failed) {
		int err = 0;
		s.dec = mpg123_new(NULL, &err);
		if (!s.dec) {
			failed = 1;
		} else {
			mpg123_param(s.dec, MPG123_FLAGS, MPG123_QUIET, 0);
			mpg123_format_none(s.dec);
			static const long rates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
			for (size_t i = 0; i < sizeof rates / sizeof *rates; i++)
				mpg123_format(s.dec, rates[i], MPG123_MONO | MPG123_STEREO, MPG123_ENC_SIGNED_16);
			if (mpg123_open_feed(s.dec) != MPG123_OK) failed = 1;
		}
	}
	if (!failed && !is_aborted(m)) media_probe_seek(m, &s);
	if (s.failed) failed = 1;
	if (!failed && !is_aborted(m)) {
		CURL *c = curl_easy_init();
		CURLU *url = media_url(m);
		if (!c || !url) {
			if (c) curl_easy_cleanup(c);
			if (url) curl_url_cleanup(url);
			failed = 1;
		} else {
			curl_easy_setopt(c, CURLOPT_CURLU, url);
			char range[64];
			s.http_status = 0;
			s.skip_bytes = 0;
			if (m->base_ms) {
				uint64_t offset = s.seek_offset_set ? s.seek_offset : (uint64_t)m->base_ms * 16ULL;
				s.skip_bytes = offset;
				snprintf(range, sizeof range, "%llu-", (unsigned long long)offset);
				curl_easy_setopt(c, CURLOPT_RANGE, range);
			}
			curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
			curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https,http");
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
			curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 512L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 3L);
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(c, CURLOPT_USERAGENT, "lx06-assistant-media/1");
			curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, header_cb);
			curl_easy_setopt(c, CURLOPT_HEADERDATA, &s);
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer_cb);
			curl_easy_setopt(c, CURLOPT_XFERINFODATA, &s);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
			CURLcode code = curl_easy_perform(c);
			curl_easy_cleanup(c);
			curl_url_cleanup(url);
			if (code != CURLE_OK) {
				if (!is_aborted(m)) {
					fprintf(stderr, "media: fetch failed (curl %d)\n", (int)code);
					failed = 1;
				}
			}
		}
	}
	if (!failed && !s.failed && !is_aborted(m)) {
		/* Drain any remaining decoded frames before declaring end-of-stream. */
		if (s.kind == KIND_MP3 && decode_mp3(&s)) failed = 1;
	}
	if (!failed && s.failed) failed = 1;
	if (!failed && !is_aborted(m) && !s.frames) failed = 1;
	/* Wait for lx06-sound to confirm that the queued tail was played out. */
	if (!failed && !is_aborted(m)) {
		int ending = 0;
		for (;;) {
			if (apply_pause(&s)) {
				if (!is_aborted(m)) failed = 1;
				break;
			}
			if (!ending) {
				if (send_ctl(&s, 'E')) { failed = 1; break; }
				ending = 1;
			}
			struct pollfd pfd = { .fd = s.snd, .events = POLLIN };
			poll(&pfd, 1, 50);
			yield_to_other(&s);
			if (s.played_out || s.failed) break;
			if (is_aborted(m)) break;
		}
	}
	if (s.failed) failed = 1;
	if (s.dec) {
		mpg123_close(s.dec);
		mpg123_delete(s.dec);
	}
	if (s.snd >= 0) close(s.snd);
	free(s.pkt);
	uint32_t final_pos = position_ms(s.frames, s.rate) + s.base_ms;
	pthread_mutex_lock(&m->mu);
	int aborted = m->abort_flag;
	if (!aborted) {
		if (failed) {
			m->st.state = MEDIA_ERROR;
			if (final_pos) m->st.position_ms = final_pos;
		} else {
			m->st.state = MEDIA_STOPPED;
			m->st.position_ms = final_pos;
		}
	}
	m->exit_code = aborted ? -2 : failed ? -1 : 0;
	m->thread_done = 1;
	pthread_cond_broadcast(&m->cond);
	wake_main(m);
	pthread_mutex_unlock(&m->mu);
	return NULL;
}

static void join_locked(struct media_player *m)
{
	pthread_t th = m->th;
	m->running = 0;
	m->thread_done = 0;
	pthread_mutex_unlock(&m->mu);
	pthread_join(th, NULL);
	pthread_mutex_lock(&m->mu);
}

struct media_player *media_player_new(const char *sound_socket)
{
	if (!sound_socket || strlen(sound_socket) >= 108) return NULL;
	static int curl_ready;
	if (!curl_ready) {
		if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return NULL;
		curl_ready = 1;
	}
#if MPG123_API_VERSION < 46
	mpg123_init();
#endif
	struct media_player *m = calloc(1, sizeof *m);
	if (!m) return NULL;
	snprintf(m->sock, sizeof m->sock, "%s", sound_socket);
	pthread_mutex_init(&m->mu, NULL);
	pthread_cond_init(&m->cond, NULL);
	if (pipe2(m->notify, O_CLOEXEC | O_NONBLOCK)) {
		pthread_mutex_destroy(&m->mu);
		pthread_cond_destroy(&m->cond);
		free(m);
		return NULL;
	}
	m->st.state = MEDIA_IDLE;
	return m;
}

void media_player_free(struct media_player *m)
{
	if (!m) return;
	pthread_mutex_lock(&m->mu);
	if (m->running) {
		m->abort_flag = 1;
		m->paused = 0;
		pthread_cond_broadcast(&m->cond);
		while (!m->thread_done) pthread_cond_wait(&m->cond, &m->mu);
		join_locked(m);
	}
	pthread_mutex_unlock(&m->mu);
	close(m->notify[0]);
	close(m->notify[1]);
	pthread_cond_destroy(&m->cond);
	pthread_mutex_destroy(&m->mu);
	free(m);
}

int media_player_play(struct media_player *m, const struct media_source *source, uint32_t start_ms,
		      const char *auth, const char *token)
{
	if (!m || !source || !source->id[0] || !source->uri[0]) return -1;
	if ((auth && strlen(auth) >= sizeof m->auth) || (token && strlen(token) >= sizeof m->token))
		return -1;
	pthread_mutex_lock(&m->mu);
	if (m->running) {
		pthread_mutex_unlock(&m->mu);
		return -1;
	}
	m->base_ms = start_ms;
	snprintf(m->uri, sizeof m->uri, "%s", source->uri);
	snprintf(m->auth, sizeof m->auth, "%s", auth ? auth : "");
	snprintf(m->token, sizeof m->token, "%s", token ? token : "");
	m->st = (struct media_status){ .state = MEDIA_LOADING, .position_ms = start_ms };
	snprintf(m->st.id, sizeof m->st.id, "%s", source->id);
	snprintf(m->st.title, sizeof m->st.title, "%s", source->title);
	m->abort_flag = 0;
	m->paused = 0;
	m->exit_code = 0;
	m->thread_done = 0;
	m->running = 1;
	pthread_mutex_unlock(&m->mu);
	if (pthread_create(&m->th, NULL, worker, m)) {
		pthread_mutex_lock(&m->mu);
		m->running = 0;
		m->thread_done = 0;
		m->st.state = MEDIA_ERROR;
		pthread_mutex_unlock(&m->mu);
		return -1;
	}
	return 0;
}

int media_player_pause(struct media_player *m)
{
	if (!m) return -1;
	pthread_mutex_lock(&m->mu);
	if (!m->running || m->st.state != MEDIA_PLAYING) {
		pthread_mutex_unlock(&m->mu);
		return -1;
	}
	m->paused = 1;
	m->st.state = MEDIA_PAUSED;
	pthread_cond_broadcast(&m->cond);
	wake_main(m);
	pthread_mutex_unlock(&m->mu);
	return 0;
}

int media_player_resume(struct media_player *m)
{
	if (!m) return -1;
	pthread_mutex_lock(&m->mu);
	if (!m->running || m->st.state != MEDIA_PAUSED) {
		pthread_mutex_unlock(&m->mu);
		return -1;
	}
	m->paused = 0;
	m->st.state = MEDIA_PLAYING;
	pthread_cond_broadcast(&m->cond);
	wake_main(m);
	pthread_mutex_unlock(&m->mu);
	return 0;
}

int media_player_stop(struct media_player *m)
{
	if (!m) return -1;
	pthread_mutex_lock(&m->mu);
	enum media_state state = m->st.state;
	if (!m->running || !(state == MEDIA_LOADING || state == MEDIA_PLAYING ||
			     state == MEDIA_PAUSED)) {
		pthread_mutex_unlock(&m->mu);
		return -1;
	}
	m->abort_flag = 1;
	m->paused = 0;
	m->st.state = MEDIA_IDLE;
	m->st.id[0] = 0;
	m->st.title[0] = 0;
	m->st.position_ms = 0;
	m->st.duration_ms = 0;
	pthread_cond_broadcast(&m->cond);
	wake_main(m);
	/* Deliver the stop immediately; a slow network exit is reaped by the loop. */
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 300 * 1000000L;
	if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
	while (!m->thread_done) {
		if (pthread_cond_timedwait(&m->cond, &m->mu, &until) == ETIMEDOUT) break;
	}
	if (m->thread_done) join_locked(m);
	pthread_mutex_unlock(&m->mu);
	return 0;
}

void media_player_status(struct media_player *m, struct media_status *out)
{
	if (!out) return;
	memset(out, 0, sizeof *out);
	if (!m) return;
	pthread_mutex_lock(&m->mu);
	*out = m->st;
	pthread_mutex_unlock(&m->mu);
}

int media_player_fd(struct media_player *m)
{
	return m ? m->notify[0] : -1;
}

void media_player_drain(struct media_player *m)
{
	if (!m) return;
	char buf[64];
	while (read(m->notify[0], buf, sizeof buf) > 0) { }
}

int media_player_reap(struct media_player *m, int *exit_code)
{
	if (!m) return 0;
	pthread_mutex_lock(&m->mu);
	if (m->running && m->thread_done) {
		int code = m->exit_code;
		join_locked(m);
		pthread_mutex_unlock(&m->mu);
		if (exit_code) *exit_code = code;
		return 1;
	}
	pthread_mutex_unlock(&m->mu);
	return 0;
}
