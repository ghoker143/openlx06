/* Speech from whatever speaks the OpenAI interface: POST <openai.url>/audio/speech. Only synthesis, no backend for
 * a dialog.
 *
 *   openai.url   = https://host/v1
 *   openai.key   =            (optional)
 *   openai.model = tts-1
 *   openai.voice = alloy
 *
 * libcurl runs in a thread of its own per sentence and hands the bytes over on a socket pair, one packet each:
 * 'A' data, then 'E' (complete) or 'X' (failed). Closing our end makes it stop. MP3 is asked for, but not every
 * server cares: what comes is told by its first bytes, MP3 or WAV.
 */
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "backend.h"

#define PACKET 4096

struct job { char *url, *body, *auth; int fd; };

struct oa {
	const struct backend_cb *cb;
	char url[512], key[512], model[128], voice[128];
	int fd;
	enum { UNKNOWN, MP3, WAV } kind;
	uint8_t head[2 * PACKET];	/* until the kind is known; then the odd bytes of a WAV frame */
	size_t hl;
	int rate, channels;
	uint32_t left;			/* of the samples of the WAV file; 0: it does not say */
};

static size_t job_write(char *data, size_t size, size_t n, void *ctx)
{
	struct job *j = ctx;
	char pkt[PACKET + 1];
	pkt[0] = 'A';
	for (size_t at = 0, len; at < size * n; at += len) {
		len = size * n - at < PACKET ? size * n - at : PACKET;
		memcpy(pkt + 1, data + at, len);
		if (send(j->fd, pkt, len + 1, MSG_NOSIGNAL) < 0) return 0;
	}
	return size * n;
}

static void job_free(struct job *j)
{
	free(j->url);
	free(j->body);
	free(j->auth);
	free(j);
}

static void *job_run(void *ctx)
{
	struct job *j = ctx;
	CURL *c = curl_easy_init();
	struct curl_slist *h = curl_slist_append(NULL, "Content-Type: application/json");
	CURLcode r = CURLE_FAILED_INIT;
	long status = 0;
	if (j->auth) h = curl_slist_append(h, j->auth);
	if (c && h) {
		curl_easy_setopt(c, CURLOPT_URL, j->url);
		curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
		curl_easy_setopt(c, CURLOPT_POSTFIELDS, j->body);
		curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(c, CURLOPT_USERAGENT, "lx06-assistant/1");
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, job_write);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, j);
		r = curl_easy_perform(c);
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
	}
	if (r && r != CURLE_WRITE_ERROR) fprintf(stderr, "openai: no speech: %s (HTTP %ld)\n", curl_easy_strerror(r), status);
	send(j->fd, r ? "X" : "E", 1, MSG_NOSIGNAL);
	close(j->fd);
	curl_slist_free_all(h);
	if (c) curl_easy_cleanup(c);
	job_free(j);
	return NULL;
}

static void *oa_create(const struct config *cfg, const struct backend_cb *cb)
{
	struct oa *o = calloc(1, sizeof *o);
	if (!o) return NULL;
	o->cb = cb;
	o->fd = -1;
	snprintf(o->url, sizeof o->url, "%s", config_get(cfg, "openai.url", ""));
	snprintf(o->key, sizeof o->key, "%s", config_get(cfg, "openai.key", ""));
	snprintf(o->model, sizeof o->model, "%s", config_get(cfg, "openai.model", "tts-1"));
	snprintf(o->voice, sizeof o->voice, "%s", config_get(cfg, "openai.voice", "alloy"));
	size_t n = strlen(o->url);
	while (n && o->url[n - 1] == '/') o->url[--n] = 0;
	if (!n) {
		fprintf(stderr, "openai: openai.url is not set\n");
		free(o);
		return NULL;
	}
	return o;
}

static void oa_cancel(void *b)
{
	struct oa *o = b;
	if (o->fd >= 0) close(o->fd);
	o->fd = -1;
}

static void oa_destroy(void *b)
{
	oa_cancel(b);
	free(b);
}

static int oa_available(void *b) { (void)b; return 1; }

static int oa_say(void *b, const char *text)
{
	struct oa *o = b;
	int sv[2];
	oa_cancel(o);
	struct job *j = calloc(1, sizeof *j);
	if (!j) return -1;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) { free(j); return -1; }
	cJSON *q = cJSON_CreateObject();
	cJSON_AddStringToObject(q, "model", o->model);
	cJSON_AddStringToObject(q, "voice", o->voice);
	cJSON_AddStringToObject(q, "input", text);
	cJSON_AddStringToObject(q, "response_format", "mp3");
	j->body = cJSON_PrintUnformatted(q);
	cJSON_Delete(q);
	j->fd = sv[1];
	int bad = asprintf(&j->url, "%s/audio/speech", o->url) < 0;
	if (*o->key) bad |= asprintf(&j->auth, "Authorization: Bearer %s", o->key) < 0;
	pthread_t t;
	if (bad || !j->body || pthread_create(&t, NULL, job_run, j)) {
		close(sv[0]);
		close(sv[1]);
		job_free(j);
		return -1;
	}
	pthread_detach(t);
	fcntl(sv[0], F_SETFL, O_NONBLOCK);
	o->fd = sv[0];
	o->kind = UNKNOWN;
	o->hl = 0;
	return 1;
}

static void oa_finish(struct oa *o, int error)
{
	oa_cancel(o);
	o->cb->audio_end(o->cb->ctx, error);
}

static uint32_t le(const uint8_t *p, int n)
{
	uint32_t v = 0;
	while (n--) v = v << 8 | p[n];
	return v;
}

/* samples of a WAV file, in pieces of any length */
static void wav(struct oa *o, const uint8_t *p, size_t n)
{
	int16_t out[PACKET];
	size_t frame = 2u * (unsigned)o->channels, k = 0;
	if (o->left != UINT32_MAX) {	/* what follows the samples is no sound */
		if (n > o->left) n = o->left;
		o->left -= (uint32_t)n;
	}
	while (n--) {
		o->head[o->hl++] = *p++;
		if (o->hl < frame) continue;
		int v = (int16_t)le(o->head, 2);
		if (o->channels == 2) v = (v + (int16_t)le(o->head + 2, 2)) / 2;
		o->hl = 0;
		out[k++] = (int16_t)v;
	}
	if (k) o->cb->audio(o->cb->ctx, "pcm", o->rate, out, k * 2);
}

/* 0, or -1: this is nothing we can play */
static int feed(struct oa *o, const uint8_t *p, size_t n)
{
	if (o->kind == MP3) { o->cb->audio(o->cb->ctx, "mp3", 0, p, n); return 0; }
	if (o->kind == WAV) { wav(o, p, n); return 0; }
	if (o->hl + n > sizeof o->head) return -1;
	memcpy(o->head + o->hl, p, n);
	o->hl += n;
	if (o->hl < 12) return 0;
	const uint8_t *h = o->head;
	if (!memcmp(h, "ID3", 3) || (h[0] == 0xff && (h[1] & 0xe0) == 0xe0)) {
		o->kind = MP3;
		o->cb->audio(o->cb->ctx, "mp3", 0, h, o->hl);
		return 0;
	}
	if (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return -1;
	o->rate = 0;
	for (size_t at = 12; at + 8 <= o->hl;) {
		uint32_t len = le(h + at + 4, 4);
		if (!memcmp(h + at, "data", 4)) {
			if (o->rate < 8000 || o->rate > 48000) return -1;
			/* made on the fly, the length is not known: 0 or something enormous */
			o->left = len && len < 0x7fffff00 ? len : UINT32_MAX;
			o->kind = WAV;
			uint8_t rest[sizeof o->head];
			size_t rn = o->hl - at - 8;
			memcpy(rest, h + at + 8, rn);
			o->hl = 0;
			wav(o, rest, rn);
			return 0;
		}
		if (len > sizeof o->head) return -1;
		if (!memcmp(h + at, "fmt ", 4)) {
			if (at + 24 > o->hl) return 0;
			uint32_t fmt = le(h + at + 8, 2);
			o->channels = (int)le(h + at + 10, 2);
			o->rate = (int)le(h + at + 12, 4);
			if ((fmt != 1 && fmt != 0xfffe) || o->channels < 1 || o->channels > 2 || le(h + at + 22, 2) != 16) return -1;
		}
		at += 8 + len + (len & 1);
	}
	return 0;
}

static int oa_fds(void *b, struct pollfd *p, int max)
{
	struct oa *o = b;
	if (o->fd < 0 || max < 1) return 0;
	p[0] = (struct pollfd){ .fd = o->fd, .events = POLLIN };
	return 1;
}

static void oa_handle(void *b, const struct pollfd *p, int n)
{
	struct oa *o = b;
	uint8_t pkt[PACKET + 1];
	if (n < 1 || o->fd < 0 || p[0].fd != o->fd || !p[0].revents) return;
	/* the player's callbacks may cancel us */
	for (int i = 0, fd = o->fd; i < 16 && o->fd == fd; i++) {
		ssize_t r = recv(fd, pkt, sizeof pkt, 0);
		if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
		if (r <= 0 || pkt[0] == 'X') { oa_finish(o, -1); return; }
		if (pkt[0] == 'E') { oa_finish(o, 0); return; }
		if (feed(o, pkt + 1, (size_t)r - 1)) {
			fprintf(stderr, "openai: neither MP3 nor 16-bit WAV\n");
			oa_finish(o, -1);
			return;
		}
	}
}

static int oa_timeout(void *b) { (void)b; return -1; }
static void oa_tick(void *b) { (void)b; }

const struct backend_ops backend_openai = {
	.name = "openai",
	.create = oa_create, .destroy = oa_destroy,
	.say = oa_say, .say_available = oa_available, .say_cancel = oa_cancel,
	.fds = oa_fds, .handle = oa_handle, .timeout_ms = oa_timeout, .tick = oa_tick,
};
