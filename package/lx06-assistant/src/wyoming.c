/* Wyoming backend (https://github.com/rhasspy/wyoming): a Wyoming ASR server turns the utterance into
 * text; answers come from the core's text hook and are spoken by a Wyoming TTS server.
 *
 *   wyoming.asr      = tcp://host:10300
 *   wyoming.tts      = tcp://host:10200   (optional)
 *   wyoming.language = zh                  (optional)
 *   wyoming.voice    =                     (optional TTS voice name)
 *   wyoming.strip_wake = 1                 (drop the wake word from the audio sent to ASR)
 *
 * Message: one JSON header line {"type", "data", "data_length", "payload_length"}, then data_length bytes of
 * JSON merged into "data", then payload_length bytes of payload.
 */
#include <cjson/cJSON.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "backend.h"
#include "net.h"

struct conn {
	int fd;
	char *buf;
	size_t len, cap;
};

struct wy {
	const struct backend_cb *cb;
	char asr[256], tts[256], lang[32], voice[64];
	struct conn a, t;	/* asr and tts connections */
	int tts_rate, strip_wake, tts_pending;
	size_t skip;		/* wake-word samples still to drop */
};

static int send_event(int fd, const char *type, cJSON *data, const void *payload, size_t plen)
{
	cJSON *h = cJSON_CreateObject();
	cJSON_AddStringToObject(h, "type", type);
	cJSON_AddStringToObject(h, "version", "1.5.2");
	if (data) cJSON_AddItemToObject(h, "data", data);
	if (plen) cJSON_AddNumberToObject(h, "payload_length", (double)plen);
	char *s = cJSON_PrintUnformatted(h);
	cJSON_Delete(h);
	if (!s) return -1;
	size_t n = strlen(s);
	s[n] = '\n';	/* cJSON allocates n + 1 */
	int r = net_write_all(fd, s, n + 1);
	free(s);
	if (!r && plen) r = net_write_all(fd, payload, plen);
	return r;
}

static cJSON *audio_fmt(int rate)
{
	cJSON *d = cJSON_CreateObject();
	cJSON_AddNumberToObject(d, "rate", rate);
	cJSON_AddNumberToObject(d, "width", 2);
	cJSON_AddNumberToObject(d, "channels", 1);
	return d;
}

static void conn_close(struct conn *c)
{
	if (c->fd >= 0) close(c->fd);
	c->fd = -1;
	c->len = 0;
}

/* Parse complete events out of c->buf; calls fn for each. Returns -1 on a protocol error. */
static int parse_events(struct conn *c, void (*fn)(struct wy *, const char *, cJSON *, const uint8_t *, size_t),
			struct wy *w)
{
	for (;;) {
		char *nl = memchr(c->buf, '\n', c->len);
		if (!nl) return 0;
		size_t hl = nl - c->buf + 1;
		*nl = 0;
		cJSON *h = cJSON_Parse(c->buf);
		*nl = '\n';
		if (!h) return -1;
		cJSON *dl = cJSON_GetObjectItem(h, "data_length"), *pl = cJSON_GetObjectItem(h, "payload_length");
		size_t dn = cJSON_IsNumber(dl) ? (size_t)dl->valuedouble : 0, pn = cJSON_IsNumber(pl) ? (size_t)pl->valuedouble : 0;
		if (c->len < hl + dn + pn) { cJSON_Delete(h); return 0; }
		cJSON *data = cJSON_GetObjectItem(h, "data");
		if (!data) { data = cJSON_CreateObject(); cJSON_AddItemToObject(h, "data", data); }
		if (dn) {
			cJSON *extra = cJSON_ParseWithLength(c->buf + hl, dn);
			for (cJSON *it = extra ? extra->child : NULL; it; it = it->next)
				cJSON_AddItemReferenceToObject(data, it->string, it);
			fn(w, cJSON_GetStringValue(cJSON_GetObjectItem(h, "type")), data, (uint8_t *)c->buf + hl + dn, pn);
			cJSON_Delete(h);
			cJSON_Delete(extra);
		} else {
			fn(w, cJSON_GetStringValue(cJSON_GetObjectItem(h, "type")), data, (uint8_t *)c->buf + hl, pn);
			cJSON_Delete(h);
		}
		if (c->fd < 0) return 0;	/* the handler closed the connection */
		memmove(c->buf, c->buf + hl + dn + pn, c->len - hl - dn - pn);
		c->len -= hl + dn + pn;
	}
}

static int conn_read(struct conn *c)
{
	if (c->cap - c->len < 65536) {
		size_t nc = c->cap ? c->cap * 2 : 131072;
		char *nb = realloc(c->buf, nc);
		if (!nb) return -1;
		c->buf = nb;
		c->cap = nc;
	}
	ssize_t r = read(c->fd, c->buf + c->len, c->cap - c->len - 1);
	if (r < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
	if (r <= 0) return -1;
	c->len += r;
	return 0;
}

static void *wy_create(const struct config *cfg, const struct backend_cb *cb)
{
	struct wy *w = calloc(1, sizeof *w);
	if (!w) return NULL;
	w->cb = cb;
	snprintf(w->asr, sizeof w->asr, "%s", config_get(cfg, "wyoming.asr", ""));
	snprintf(w->tts, sizeof w->tts, "%s", config_get(cfg, "wyoming.tts", ""));
	snprintf(w->lang, sizeof w->lang, "%s", config_get(cfg, "wyoming.language", "zh"));
	snprintf(w->voice, sizeof w->voice, "%s", config_get(cfg, "wyoming.voice", ""));
	w->strip_wake = config_int(cfg, "wyoming.strip_wake", 1);
	w->a.fd = w->t.fd = -1;
	if (!*w->asr && !*w->tts) {
		fprintf(stderr, "wyoming: neither wyoming.asr nor wyoming.tts is set\n");
		free(w);
		return NULL;
	}
	return w;
}

static void wy_destroy(void *b)
{
	struct wy *w = b;
	conn_close(&w->a);
	conn_close(&w->t);
	free(w->a.buf);
	free(w->t.buf);
	free(w);
}

static int wy_begin(void *b, const struct wake_info *wi)
{
	struct wy *w = b;
	w->skip = w->strip_wake && wi->wake_samples > 0 ? (size_t)wi->wake_samples : 0;
	conn_close(&w->a);
	if (!*w->asr || (w->a.fd = net_connect_url(w->asr, 3000)) < 0) return -1;
	cJSON *d = cJSON_CreateObject();
	if (*w->lang) cJSON_AddStringToObject(d, "language", w->lang);
	if (send_event(w->a.fd, "transcribe", d, NULL, 0) || send_event(w->a.fd, "audio-start", audio_fmt(16000), NULL, 0)) {
		conn_close(&w->a);
		return -1;
	}
	return 0;
}

static int wy_audio(void *b, const int16_t *pcm, size_t n)
{
	struct wy *w = b;
	if (w->a.fd < 0) return -1;
	size_t k = w->skip < n ? w->skip : n;
	w->skip -= k;
	pcm += k;
	n -= k;
	if (!n) return 0;
	return send_event(w->a.fd, "audio-chunk", audio_fmt(16000), pcm, n * sizeof *pcm);
}

static int wy_end(void *b, int cancel)
{
	struct wy *w = b;
	if (w->a.fd < 0) return -1;
	if (cancel) { conn_close(&w->a); return 0; }	/* cancel: drop silently, no done */
	return send_event(w->a.fd, "audio-stop", NULL, NULL, 0);
}

static void wy_tts_finish(struct wy *w, int error)
{
	if (!w->tts_pending) { conn_close(&w->t); return; }
	w->tts_pending = 0;
	conn_close(&w->t);
	w->cb->audio_end(w->cb->ctx, error);
}

static void wy_say_cancel(void *b)
{
	struct wy *w = b;
	w->tts_pending = 0;
	conn_close(&w->t);
}

static int wy_say_available(void *b)
{
	struct wy *w = b;
	return *w->tts != 0;
}

static int wy_say(void *b, const char *text)
{
	struct wy *w = b;
	if (!*w->tts) return 0;
	wy_say_cancel(b);
	if ((w->t.fd = net_connect_url(w->tts, 1500)) < 0) return -1;
	cJSON *d = cJSON_CreateObject();
	cJSON_AddStringToObject(d, "text", text);
	if (*w->voice) cJSON_AddStringToObject(cJSON_AddObjectToObject(d, "voice"), "name", w->voice);
	if (send_event(w->t.fd, "synthesize", d, NULL, 0)) { conn_close(&w->t); return -1; }
	w->tts_pending = 1;
	return 1;
}

static void on_asr(struct wy *w, const char *type, cJSON *data, const uint8_t *p, size_t pn)
{
	(void)p; (void)pn;
	if (type && !strcmp(type, "transcript")) {
		const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(data, "text"));
		const char *sp = cJSON_GetStringValue(cJSON_GetObjectItem(data, "speaker_id"));
		if (!sp) sp = cJSON_GetStringValue(cJSON_GetObjectItem(data, "speaker"));
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(data, "speaker_name"));
		if (sp && *sp && w->cb->speaker) w->cb->speaker(w->cb->ctx, sp, name);
		w->cb->text(w->cb->ctx, t ? t : "", 1);
		conn_close(&w->a);
		w->cb->done(w->cb->ctx, 0);
	}
}

static void on_tts(struct wy *w, const char *type, cJSON *data, const uint8_t *p, size_t pn)
{
	if (!type || !w->tts_pending) return;
	if (!strcmp(type, "audio-start") || !strcmp(type, "audio-chunk")) {
		cJSON *r = cJSON_GetObjectItem(data, "rate");
		if (cJSON_IsNumber(r)) w->tts_rate = (int)r->valuedouble;
		if (pn) w->cb->audio(w->cb->ctx, "pcm", w->tts_rate ? w->tts_rate : 22050, p, pn);
	} else if (!strcmp(type, "audio-stop")) {
		wy_tts_finish(w, 0);
	} else if (!strcmp(type, "error")) {
		wy_tts_finish(w, -1);
	}
}

static int wy_fds(void *b, struct pollfd *p, int max)
{
	struct wy *w = b;
	int n = 0;
	if (w->a.fd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = w->a.fd, .events = POLLIN };
	if (w->t.fd >= 0 && n < max) p[n++] = (struct pollfd){ .fd = w->t.fd, .events = POLLIN };
	return n;
}

static void wy_handle(void *b, const struct pollfd *p, int n)
{
	struct wy *w = b;
	for (int i = 0; i < n; i++) {
		if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
		if (p[i].fd == w->a.fd) {
			if (conn_read(&w->a) || parse_events(&w->a, on_asr, w)) {
				conn_close(&w->a);
				w->cb->done(w->cb->ctx, -1);
			}
		} else if (p[i].fd == w->t.fd) {
			if (conn_read(&w->t) || parse_events(&w->t, on_tts, w))
				wy_tts_finish(w, -1);
		}
	}
}

static int wy_timeout(void *b) { (void)b; return -1; }
static void wy_tick(void *b) { (void)b; }

const struct backend_ops backend_wyoming = {
	.name = "wyoming",
	.create = wy_create, .destroy = wy_destroy,
	.begin = wy_begin, .audio = wy_audio, .end = wy_end,
	.say = wy_say, .say_available = wy_say_available, .say_cancel = wy_say_cancel,
	.fds = wy_fds, .handle = wy_handle, .timeout_ms = wy_timeout, .tick = wy_tick,
};
