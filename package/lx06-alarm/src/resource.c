/* Runs in a disposable child. Only the alarm daemon owns the sound connection,
 * so cancelling a stalled cloud request also discards any queued playback. */
#include "resource.h"
#include "backend.h"
#include <curl/curl.h>
#include <curl/mprintf.h>
#include <mpg123.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CACHE_LIMIT (2 * 1024 * 1024)

struct resource {
	int fd, done, music, failed, played, uncached, heard;
	mpg123_handle *decoder;
	long rate;
	int channels;
	char *url, *token;
	void *aivs;
	unsigned char *mp3;
	size_t len, cap;
};

static const char *field(const cJSON *o, const char *key)
{
	return cJSON_GetStringValue(cJSON_GetObjectItem(o, key)) ?: "";
}

/* App fields override the original voice request, including clearing it. */
static const char *ring_type(const char *s)
{
	if (!strncasecmp(s, "music", 5)) return "MUSIC";
	if (!strncasecmp(s, "voice", 5)) return "VOICE";
	if (!strncasecmp(s, "songlist", 8) || !strcasecmp(s, "SONG_LIST")) return "SONG_LIST";
	if (!strncasecmp(s, "scene", 5)) return "SCENE";
	return NULL;
}

static void pcm(struct resource *r, int rate, int ch, const unsigned char *data, size_t len)
{
	if (rate < 4000 || rate > 192000 || (ch != 1 && ch != 2)) return;
	struct audio_packet p = { .rate = rate, .channels = ch, .data = { 'P' } };
	size_t limit = (size_t)(rate / 10) * ch * 2;
	if (limit > sizeof p.data - 1) limit = sizeof p.data - 1;
	while (len) {
		size_t n = len < limit ? len : limit;
		memcpy(p.data + 1, data, n);
		if (send(r->fd, &p, offsetof(struct audio_packet, data) + 1 + n, MSG_NOSIGNAL) < 0) _exit(1);
		r->played = 1;
		len -= n;
		data += n;
	}
}

static int decode(struct resource *r, const unsigned char *data, size_t len)
{
	if (mpg123_feed(r->decoder, data, len) != MPG123_OK) return -1;
	for (;;) {
		unsigned char buf[8192];
		size_t n = 0;
		int rc = mpg123_read(r->decoder, buf, sizeof buf, &n);
		if (rc == MPG123_NEW_FORMAT) {
			int enc;
			if (mpg123_getformat(r->decoder, &r->rate, &r->channels, &enc) != MPG123_OK ||
			    enc != MPG123_ENC_SIGNED_16) return -1;
		}
		if (n) pcm(r, (int)r->rate, r->channels, buf, n);
		if (rc == MPG123_NEED_MORE || rc == MPG123_DONE) return 0;
		if (rc != MPG123_OK && rc != MPG123_NEW_FORMAT) return -1;
	}
}

/* Decode as the bytes arrive. Cache short ringtones for subsequent loops;
 * long music tracks stream again without growing the speaker's RAM usage. */
static size_t stream(char *data, size_t size, size_t count, void *ctx)
{
	struct resource *r = ctx;
	size_t n = size * count;
	if (decode(r, (unsigned char *)data, n)) return 0;
	if (!r->music || r->uncached) return n;
	if (n > CACHE_LIMIT - r->len) {
		r->uncached = 1;
		free(r->mp3);
		r->mp3 = NULL;
		r->cap = r->len = 0;
		return n;
	}
	if (r->len + n > r->cap) {
		size_t cap = r->cap ? r->cap : 65536;
		while (cap < r->len + n) cap *= 2;
		unsigned char *b = realloc(r->mp3, cap);
		if (!b) return 0;
		r->mp3 = b;
		r->cap = cap;
	}
	memcpy(r->mp3 + r->len, data, n);
	r->len += n;
	return n;
}

/* Like the stock mediaplayer, append URL-escaped auth and the item's token.
 * Device authorization must never be sent to an arbitrary media host. */
static int authorize(struct resource *r, CURLU *url)
{
	static const char origin[] = "https://resource.ai.xiaomi.com/";
	if (strncmp(r->url, origin, sizeof origin - 1)) return 0;
	char auth[1100] = "auth=";
	if (!r->aivs || aivs_authorization(r->aivs, auth + 5, sizeof auth - 5)) return -1;
	unsigned flags = CURLU_APPENDQUERY | CURLU_URLENCODE;
	if (curl_url_set(url, CURLUPART_QUERY, auth, flags)) return -1;
	if (r->token && *r->token) {
		char *param = curl_maprintf("token=%s", r->token);
		int failed = !param || curl_url_set(url, CURLUPART_QUERY, param, flags);
		curl_free(param);
		if (failed) return -1;
	}
	return 0;
}

static int download(struct resource *r)
{
	CURL *c = curl_easy_init();
	if (!c) return -1;
	CURLU *url = curl_url();
	if (!url || curl_url_set(url, CURLUPART_URL, r->url, CURLU_DISALLOW_USER) || authorize(r, url)) {
		curl_url_cleanup(url);
		curl_easy_cleanup(c);
		return -1;
	}
	curl_easy_setopt(c, CURLOPT_CURLU, url);
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https,http");
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 4L);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 256L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 10L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, stream);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, r);
	CURLcode code = curl_easy_perform(c);
	if (code) {
		long status = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
		fprintf(stderr, "alarm: resource download failed (curl %d, HTTP %ld)\n", code, status);
	}
	curl_easy_cleanup(c);
	curl_url_cleanup(url);
	return code == CURLE_OK ? 0 : -1;
}

static void audio(void *ctx, const char *codec, int rate, const void *data, size_t len)
{
	struct resource *r = ctx;
	if (r->music) return;
	r->heard = 1;
	if (!strcmp(codec, "pcm")) pcm(r, rate, 1, data, len);
	else if (decode(r, data, len)) r->failed = 1;
}

static void audio_end(void *ctx, int error)
{
	struct resource *r = ctx;
	if (error) r->failed = 1;
	if (!r->music) r->done = 1;
}

static void done(void *ctx, int error)
{
	struct resource *r = ctx;
	r->failed |= error;
	r->done = 1;
}

/* General.CacheResource wraps AudioPlayer.Play instructions. Also accept a
 * direct Play response. Only use media streams, never cover art or commands. */
static const char *stream_url(struct resource *r, const cJSON *p)
{
	const cJSON *item;
	cJSON_ArrayForEach(item, cJSON_GetObjectItem(p, "audio_items")) {
		const cJSON *stream = cJSON_GetObjectItem(item, "stream");
		const char *url = field(stream, "url");
		if (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7)) {
			r->token = strdup(field(stream, "token"));
			return url;
		}
	}
	return NULL;
}

static void instruction(void *ctx, const char *ns, const char *name, const char *json)
{
	struct resource *r = ctx;
	if (r->url) return;
	cJSON *p = cJSON_Parse(json);
	const char *url = NULL;
	if (!r->music && !strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "Speak")) url = field(p, "url");
	if (r->music && !strcmp(ns, "AudioPlayer") && !strcmp(name, "Play")) url = stream_url(r, p);
	if (r->music && !strcmp(ns, "General") && !strcmp(name, "CacheResource")) {
		cJSON *ins;
		cJSON_ArrayForEach(ins, cJSON_GetObjectItem(p, "instructions")) {
			url = stream_url(r, cJSON_GetObjectItem(ins, "payload"));
			if (url) break;
		}
	}
	if (url && *url) { r->url = strdup(url); r->done = 1; }
	cJSON_Delete(p);
}

static void wait_response(struct resource *r, const struct backend_ops *ops, void *b)
{
	if (mpg123_open_feed(r->decoder) != MPG123_OK) return;
	while (!r->done) {
		struct pollfd fds[2];
		int n = ops->fds(b, fds, 2);
		if (!n || poll(fds, n, 5000) <= 0) break;
		ops->handle(b, fds, n);
	}
	mpg123_close(r->decoder);
	if (r->failed || !r->url) return;
	do {
		r->played = 0;
		if (mpg123_open_feed(r->decoder) != MPG123_OK) break;
		int rc = r->len ? decode(r, r->mp3, r->len) : download(r);
		mpg123_close(r->decoder);
		if (rc) break;
	} while (r->music && r->played);
}

static void speak_text(const char *config, const char *text, int *initialized, struct resource *r)
{
	if (!*text) return;
	if (!*initialized) {
		if (mpg123_init() != MPG123_OK || !(r->decoder = mpg123_new(NULL, NULL))) return;
		mpg123_param(r->decoder, MPG123_ADD_FLAGS, MPG123_QUIET, 0);
		*initialized = 1;
	}
	struct config *cfg = config_load(config);
	int cloud = !strcmp(config_get(cfg, "backend", "aivs"), "aivs");
	struct backend_cb cb = { .ctx = r, .audio = audio, .audio_end = audio_end, .done = done, .instruction = instruction };
	/* the voice of the answers (tts.provider), then the others until one is heard */
	const char *own = config_get(cfg, "tts.provider", "xiaomi");
	const struct backend_ops *local[] = { !strcmp(own, "openai") ? &backend_openai : NULL, *config_get(cfg, "wyoming.tts", "") ? &backend_wyoming : NULL };
	for (int i = 0; i < 2 && !r->heard; i++) {
		void *w = local[i] ? local[i]->create(cfg, &cb) : NULL;
		if (!w) continue;
		r->done = r->failed = 0;
		if (local[i]->say(w, text) > 0) wait_response(r, local[i], w);
		local[i]->destroy(w);
	}
	if (cloud && !r->heard) {
		r->done = r->failed = 0;
		void *b = backend_aivs.create(cfg, &cb);
		r->aivs = b;
		if (b && !aivs_alarm_request(b, NULL, text)) wait_response(r, &backend_aivs, b);
		if (b) backend_aivs.destroy(b);
		r->aivs = NULL;
	}
	config_free(cfg);
}

void play_reminder(int fd, const char *config, const char *text)
{
	struct resource r = { .fd = fd };
	int initialized = 0;
	speak_text(config, text, &initialized, &r);
	if (initialized) {
		mpg123_delete(r.decoder);
		free(r.mp3);
		free(r.token);
		free(r.url);
	}
}

void play_resources(int fd, const char *config, const cJSON *a)
{
	const char *text = field(a, "time_reminder");
	if (!*text) text = field(a, "reminder");
	if (!*text) text = field(a, "event");
	const cJSON *tone = cJSON_GetObjectItem(a, "ringtone");
	const char *type = ring_type(cJSON_HasObjectItem(a, "ringtone_type") ? field(a, "ringtone_type") : field(tone, "type"));
	const char *query = cJSON_HasObjectItem(a, "ringtone_query") ? field(a, "ringtone_query") :
		field(cJSON_GetObjectItem(tone, "request"), "query");
	struct config *cfg = config_load(config);
	int cloud = !strcmp(config_get(cfg, "backend", "aivs"), "aivs");
	struct resource r = { .fd = fd };
	struct backend_cb cb = { .ctx = &r, .audio = audio, .audio_end = audio_end, .done = done, .instruction = instruction };
	void *b = NULL;
	if (mpg123_init() != MPG123_OK || !(r.decoder = mpg123_new(NULL, NULL))) { config_free(cfg); return; }
	mpg123_param(r.decoder, MPG123_ADD_FLAGS, MPG123_QUIET, 0);
	speak_text(config, text, &(int){1}, &r);
	if (cloud && type && *query) b = backend_aivs.create(cfg, &cb);
	r.aivs = b;
	if (b && type && *query) {
		free(r.url);
		r.url = NULL;
		r.len = r.done = r.failed = 0;
		r.music = 1;
		if (!aivs_alarm_request(b, type, query)) wait_response(&r, &backend_aivs, b);
	}
	if (b) backend_aivs.destroy(b);
	mpg123_delete(r.decoder);
	free(r.mp3);
	free(r.token);
	free(r.url);
	config_free(cfg);
}
