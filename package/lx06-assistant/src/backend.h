/* lx06-assistant speech backends.
 *
 * The core (assistant.c) owns the dialog: it hears a wake-up from lx06-audiod, streams the utterance to a
 * backend, plays what comes back and runs hooks. A backend turns audio into text and, depending on the
 * backend, an answer:
 *   aivs     Xiaomi cloud (the stock path): recognition, understanding and speech in the cloud, or
 *            recognition only for turns the local agent answers (set_turn_asr_only)
 *   openai   speech only: a server with the OpenAI interface
 *   wyoming  a Wyoming ASR server (and optionally a Wyoming TTS server): text -> text hook -> speech
 * Backends are single-threaded and driven by the core's poll() loop.
 */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

struct config;

/* the user lx06-agent runs as (package/lx06-agent/lx06-agent.mk) */
#define AGENT_UID 612

/* What a backend reports back to the core. */
struct backend_cb {
	void *ctx;
	/* recognition result; final: 0 partial, 1 final (the core answers: text hook -> say),
	 * 2 final (the backend answers itself) */
	void (*text)(void *ctx, const char *text, int final);
	/* optional trusted speaker/voiceprint id for the current utterance and, when the
	 * service reports one, the enrolled nickname (NULL otherwise) */
	void (*speaker)(void *ctx, const char *speaker_id, const char *name);
	void (*stop_capture)(void *ctx);				/* the backend detected the end of speech */
	/* answer audio: codec "pcm" (s16le mono at rate) or "mp3" (rate 0: from the stream) */
	void (*audio)(void *ctx, const char *codec, int rate, const void *data, size_t len);
	/* error is nonzero when the stream ended/failed before a valid end marker */
	void (*audio_end)(void *ctx, int error);
	void (*instruction)(void *ctx, const char *ns, const char *name, const char *json); /* other directives */
	void (*done)(void *ctx, int error);	/* the dialog is over (answer audio may still be playing) */
	/* 0 stopped, 1 playing/loading, 2 paused; used in AIVS PlaybackState. */
	int (*playback_state)(void *ctx);
	int (*playback_mode)(void *ctx);
	void (*playback_snapshot)(void *ctx, char *item, size_t size, uint32_t *position_ms);
	void (*ready)(void *ctx);		/* connected to the cloud, also after a reconnect (may be NULL) */
	void (*auth_failed)(void *ctx);		/* the cloud refused the credentials (may be NULL) */
};

struct wake_info {
	const char *kind;		/* "wakeup" or "manual" (command / follow-up turn) */
	float score, angle;
	int wake_samples;		/* leading samples of the utterance that are the wake word */
};

struct backend_ops {
	const char *name;
	void *(*create)(const struct config *cfg, const struct backend_cb *cb);
	void (*destroy)(void *b);
	/* a dialog: begin, audio (16 kHz mono s16), end of local audio; end(cancel = 1) drops the dialog
	 * (and any answer in flight) without calling done */
	int (*begin)(void *b, const struct wake_info *w);
	int (*audio)(void *b, const int16_t *pcm, size_t n);
	int (*end)(void *b, int cancel);
	/* Optional per-turn ASR-only override (AIVS): called before begin(). */
	int (*set_turn_asr_only)(void *b, int asr_only);
	/* speak text with the backend's TTS (for text hook answers); 0 if unsupported */
	int (*say)(void *b, const char *text);
	/* report whether say() can currently synthesize (optional) */
	int (*say_available)(void *b);
	/* drop the current say request and ignore its late audio; safe when idle */
	void (*say_cancel)(void *b);
	/* poll integration */
	int (*fds)(void *b, struct pollfd *p, int max);
	void (*handle)(void *b, const struct pollfd *p, int n);
	int (*timeout_ms)(void *b);	/* -1: none */
	void (*tick)(void *b);
	/* Asynchronous AudioPlayer state report (optional). */
	void (*report_playback)(void *b, int status, int mode, const char *item, uint32_t position_ms);
};

extern const struct backend_ops backend_wyoming, backend_aivs, backend_openai;

/* An isolated AIVS turn for lx06-alarm: Synthesize when type is NULL,
 * General.FetchResource otherwise. Never takes over a microphone turn. */
int aivs_alarm_request(void *b, const char *type, const char *text);
/* A text turn understood and executed by the cloud (Nlp.Request); silent: no speech answer. */
int aivs_query(void *b, const char *text, int silent);
int aivs_authorization(void *b, char *out, size_t size);
int aivs_authorization_cfg(const struct config *cfg, char *out, size_t size);

/* config.c */
struct config;
struct config *config_load(const char *path);
const char *config_get(const struct config *c, const char *key, const char *def);
int config_int(const struct config *c, const char *key, int def);
/* add a setting, in memory only */
void config_put(struct config *c, const char *key, const char *val);
/* change settings in the file and keep the rest of it, comments too; val NULL: the setting goes. 0 or -1 */
int config_write(const char *path, const char *const *key, const char *const *val, int n);
void config_free(struct config *c);
