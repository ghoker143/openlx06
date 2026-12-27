/* lx06-assistant: the voice assistant on top of lx06-audiod (the stock mico_aivs_lab / mibrain role).
 *
 *   lx06-audiod --event--> wake-up, end of speech      --asr--> utterance audio (16 kHz s16)
 *        |                                                          |
 *        +----------------------> core (this file) <----------------+
 *                                   |  backend (config "backend"): aivs | wyoming
 *                                   |  who answers (config "brain"): xiaomi | agent, see turn.c; music: media.c
 *                                   |  answer audio -> ALSA (play.c), Speaker.* -> lx06-miot
 *                                   v
 *   hooks in /etc/lx06-assistant (all optional, executable):
 *     on-state <idle|listening|thinking|speaking|executing|confirm|error>
 *     on-ready                  connected to the Xiaomi cloud (every time)
 *     on-text <text>            final recognition when the backend does not answer itself; whatever it prints
 *                               on stdout is spoken with the backend's TTS
 *     on-volume <0-100>         the volume changed (keys or app)
 *     on-instruction <ns> <name> <json payload>   directives the core does not handle (Alerts.* go to
 *                                                 lx06-alarm)
 *
 * Configuration: /etc/lx06/assistant.conf (-c), key = value; see assistant.conf.
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <pthread.h>
#include <stdint.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "backend.h"
#include "net.h"
#include "ot.h"
#include "oggopus.h"
#include "play.h"
#include "media_player.h"

#define MAX_CLIENTS 8	/* on assistant.sock */
#define MAX_PFD (24 + MAX_CLIENTS)
#define MEDIA_QUEUE 8
#define ATTEND_LINGER_MS 300

enum { ST_IDLE, ST_LISTEN, ST_THINK, ST_SPEAK, ST_EXECUTE, ST_CONFIRM, ST_ERROR };
static const char *state_name[] = { "idle", "listening", "thinking", "speaking", "executing", "confirm", "error" };

struct core {
	const struct config *cfg;
	const struct backend_ops *ops;
	void *be;
	struct player *pl;
	struct media_player *mp;
	/* media.c */
	struct media_source media_queue[MEDIA_QUEUE];
	char media_token[MEDIA_QUEUE][513], media_auth[1100];
	int media_count, media_index;
	int media_owned;	/* the one stream belongs to a client, see "media" in turn.c */
	int media_mode;		/* 0 in order, 1 repeat one, 2 repeat all, 3 shuffle */
	cJSON *media_pending;	/* AudioPlayer.Play payload waiting for the answer to end */
	struct { int playing, control, last; } bt;	/* the phone on Bluetooth; last: it played after our own music */
	char reported_playback_item[33];
	int reported_playback_mode;
	const char *sockdir, *hookdir;
	const char *alarm_sock;	/* lx06-alarm: Alerts.* directives go there */
	int verbose;

	int ev_fd, asr_fd;
	int asr_used;		/* this asr connection already carried an utterance: drain until EOF */
	char ev_buf[1024];
	size_t ev_len;
	long long next_connect_ms;

	struct wake_info wake;
	char wake_kind[16];
	int dialog;		/* begun and the backend has not called done */
	int mic_muted;
	int listening;		/* local audio still streaming to the backend */
	int heard_voice;	/* "vad begin" seen for this utterance */
	int answering;		/* backend audio stream open */
	int say_pending;	/* text hook answer handed to the backend TTS */
	int expect_speech;	/* open another turn when the answer is over */
	int chimed;		/* the wake sound for the coming utterance is playing: don't stop it */
	int state;

	/* wake sounds (wake.sound): a few short clips, one picked at random per wake-up */
	struct clip { int16_t *pcm; size_t frames; int rate, channels; } clip[8];
	int nclips;
	struct clip go_on;	/* the microphone opens again within a conversation: a short tone, no "我在" */
	struct clip vol_tone;	/* the stock volume.opus, played after a remote volume change */

	int attend_fd;		/* open while somebody is attended to: lx06-sound keeps everything else down */
	long long attend_until;

	/* lx06-miot's local bus (volume / night-mode notifications) */
	int bus_fd;
	long long bus_next_ms;
	long long renew_asked_ms;	/* last local.renew_token sent after a 401 */
	int volume;		/* lx06-miot's volume (percent), -1 = not known yet */
	char did[64];
	int night_light, night_valid;	/* effective nightmode.current.light == night */
	int playing_state;	/* playing-state 3.1: 0 idle, 1 playing, 2 paused (speech only, not chimes) */
	int speech_stream;	/* backend/TTS audio queued for playback */
	char audio_id[64];	/* current speech id (7.4 audio-id / play_song_detail) */
	unsigned long long audio_seq;
	cJSON *pending_wakeup;	/* cloud wakeup action id waiting for the real audiod event */
	long long pending_wakeup_until;
	uint8_t *chime_mp3;
	size_t chime_mp3_len;

	/* device-cloud token renewal (ot.c) in a child process */
	int ot_on;
	pid_t ot_pid;
	time_t ot_next;
	int ot_backoff;

	pid_t text_pid;
	int text_fd;
	char text_out[4096];
	size_t text_len;

	/* TTS request lifecycle: synthesis and playback are tracked separately so a
	 * silent/aborted stream or a lost sound service cannot be reported as success. */
	const struct backend_ops *tts_ops;
	void *tts_be;
	/* who can speak, the chosen one (tts.provider) first; the others take over when it fails */
	struct voice { const struct backend_ops *ops; void *be; long long down_until; } voice[3], trial;
	int nvoices, speaking;	/* index of the one that has been asked, -1: the trial of new settings */
	char *say_text;
	const struct backend_cb *cb;
	const char *conf;	/* our configuration file */
	int tts_active;		/* request accepted, audio-end not received yet */
	int tts_got_audio;	/* at least one non-empty audio payload accepted */
	int say_active;		/* logical speech from request start through playback */
	int say_failed;
	unsigned tts_generation;
	long long tts_started_ms;
	long long tts_first_timeout_ms;

	/* turn.c */
	int brain_agent;	/* config brain = agent */
	int srv, cl[MAX_CLIENTS];
	int watch[MAX_CLIENTS];	/* "watch" in turn.c: 1 asked, 2 knows the state in watched */
	char watched[48];
	int brain;		/* index of the agent in cl, -1 none */
	int cloud_turn;		/* the current (or last) backend turn is Xiaomi's (or the text hook's) to answer */
	int next_follow_up, next_xiaomi;	/* the utterance we opened the microphone for */
	struct { uint64_t id; int open, final, silent; long long deadline; } turn;	/* silent: no spoken answer */
	struct { int busy, client, more, listen; uint64_t turn; } saying;
	struct { int busy, client; uint64_t turn; long long until; } ask;	/* silent ask_xiaomi */
	char speaker_id[65];	/* voiceprint id of this utterance, empty when unknown */
	char speaker_name[65];	/* its enrolled nickname */
};

static void bus_action_reply(struct core *c, const cJSON *id, int code);
static void bus_notify_playing(struct core *c);
static void update_playing(struct core *c);

static int speech_busy(struct core *c);
static void media_directive(struct core *c, const char *name, const char *json);
static int media_control(struct core *c, const char *command, const cJSON *p);
static int bt_command(struct core *c, const char *action);
static void turn_text(struct core *c, const char *text, int silent);
static int turn_app_text(struct core *c, const char *text, int silent);
static void turn_stopped(struct core *c);
static void turn_backend_done(struct core *c, int error);
static cJSON *turn_event(struct core *c, const char *event);
static void turn_send(struct core *c, int client, cJSON *m);
static cJSON *turn_words(struct core *c, const char *event, const char *text);

static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void hook_path(struct core *c, const char *name, char *out, size_t n)
{
	snprintf(out, n, "%s/%s", c->hookdir, name);
}

/* Run a hook without waiting for it; returns the pid or -1. With out != NULL its stdout is a pipe. */
static pid_t run_hook(struct core *c, const char *name, char *const args[], int *out)
{
	char path[256];
	hook_path(c, name, path, sizeof path);
	if (access(path, X_OK)) return -1;
	int pfd[2] = { -1, -1 };
	if (out && pipe2(pfd, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		char *argv[8];
		int n = 0;
		argv[n++] = path;
		for (int i = 0; args && args[i] && n < 7; i++) argv[n++] = args[i];
		argv[n] = NULL;
		if (out) dup2(pfd[1], 1);
		else { int nul = open("/dev/null", O_WRONLY); if (nul >= 0) dup2(nul, 1); }
		setenv("LX06_BACKEND", c->ops->name, 1);
		execv(path, argv);
		_exit(127);
	}
	if (out) {
		close(pfd[1]);
		if (pid < 0) { close(pfd[0]); return -1; }
		*out = pfd[0];
		fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	}
	return pid;
}

static void set_state(struct core *c, int st)
{
	if (st == c->state) return;
	c->state = st;
	if (c->verbose) fprintf(stderr, "state: %s\n", state_name[st]);
	char *args[] = { (char *)state_name[st], NULL };
	run_hook(c, "on-state", args, NULL);
}

/* a property of the speaker set through lx06-miot (it owns volume and mute); 0 or -1 (no bus) */
static int bus_device_set(struct core *c, int piid, cJSON *value)
{
	if (c->bus_fd < 0) { cJSON_Delete(value); return -1; }
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -10);
	cJSON_AddStringToObject(m, "method", "local.device_set");
	cJSON *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(p, "siid", 2);
	cJSON_AddNumberToObject(p, "piid", piid);
	cJSON_AddItemToObject(p, "value", value);
	char *s = cJSON_PrintUnformatted(m);
	int rc = s && send(c->bus_fd, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) >= 0 ? 0 : -1;
	free(s);
	cJSON_Delete(m);
	return rc;
}

/* Consumed even on failure. Only local.volume confirms the new state. */
static int speaker(struct core *c, const char *name, const cJSON *params)
{
	if (!strcmp(name, "SetMute")) {
		const cJSON *mute = cJSON_GetObjectItem(params, "mute");
		if (cJSON_IsBool(mute)) bus_device_set(c, 2, cJSON_CreateBool(cJSON_IsTrue(mute)));
		return 1;
	}
	int adjust = !strcmp(name, "AdjustVolume");
	if (!adjust && strcmp(name, "SetVolume")) return 0;
	const cJSON *v = cJSON_GetObjectItem(params, "volume");
	if (!cJSON_IsNumber(v) || v->valuedouble != v->valueint || v->valueint < -100 || v->valueint > 100) return 1;
	int pct = v->valueint;
	if (adjust) {
		if (c->volume < 0) return 1;
		pct += c->volume;
		if (pct < 1) pct = 1;
		if (pct > 100) pct = 100;
	}
	if (pct >= 0) bus_device_set(c, 1, cJSON_CreateNumber(pct));
	return 1;
}

/* ---- backend callbacks ---- */

static void maybe_idle(struct core *c)
{
	if (c->dialog || c->answering || c->say_pending || c->text_pid > 0 || player_busy(c->pl) ||
	    c->turn.open) return;
	if (c->expect_speech && c->ev_fd >= 0) {	/* multi-turn: listen again without a wake word */
		c->expect_speech = 0;
		c->next_xiaomi = c->cloud_turn;	/* whoever asked hears the answer */
		net_write_all(c->ev_fd, "wakeup\n", 7);
		return;
	}
	c->expect_speech = 0;
	set_state(c, ST_IDLE);
}

/* another server than the one the dialog is with */
static const struct backend_ops *voice_ops(const char *name)
{
	return !strcmp(name, "wyoming") ? &backend_wyoming : !strcmp(name, "openai") ? &backend_openai : NULL;
}

static void voices_build(struct core *c)
{
	const struct backend_ops *own = voice_ops(config_get(c->cfg, "tts.provider", "xiaomi"));
	const struct backend_ops *all[] = { own, c->ops, *config_get(c->cfg, "wyoming.tts", "") ? &backend_wyoming : NULL };
	for (int i = 0; i < 3; i++) {
		int have = !all[i];
		for (int k = 0; k < c->nvoices; k++) have |= c->voice[k].ops == all[i];
		if (have) continue;
		void *be = all[i] == c->ops ? c->be : all[i]->create(c->cfg, c->cb);
		if (be) c->voice[c->nvoices++] = (struct voice){ .ops = all[i], .be = be };
	}
}

/* Ask a voice that did not answer again only after a while: trying costs the listener time. */
static void voice_down(struct core *c, int i)
{
	if (i < 0 || i + 1 >= c->nvoices || c->voice[i].ops == c->ops) return;
	fprintf(stderr, "assistant: no speech from %s, using %s\n", c->voice[i].ops->name, c->voice[i + 1].ops->name);
	c->voice[i].down_until = now_ms() + 60000;
}

/* say_text with the first voice from `i` on that takes it */
static int speech_from(struct core *c, int i)
{
	struct voice *v = NULL;
	int r = -1;
	for (; i < c->nvoices; i++) {
		v = i < 0 ? &c->trial : &c->voice[i];
		if (i >= 0 && i + 1 < c->nvoices && now_ms() < v->down_until) continue;
		if ((r = v->ops->say(v->be, c->say_text)) > 0) break;
		if (i < 0) return -1;	/* a trial is for this one alone */
		voice_down(c, i);
	}
	if (r <= 0) return r;
	player_clear_failed(c->pl);
	c->speaking = i;
	c->tts_ops = v->ops;
	c->tts_be = v->be;
	c->tts_active = 1;
	c->tts_got_audio = 0;
	c->say_active = 1;
	c->say_failed = 0;
	c->say_pending = 1;
	c->tts_generation++;
	c->tts_started_ms = now_ms();
	return r;
}

/* `trial`: with the voice of the settings that are being tried */
static int speech_begin(struct core *c, const char *text, int trial)
{
	if (c->say_pending || c->tts_active || c->say_active) return -1;
	char *t = strdup(text);
	if (!t) return -1;
	free(c->say_text);
	c->say_text = t;
	return speech_from(c, trial ? -1 : 0);
}

static int speech_start(struct core *c, const char *text) { return speech_begin(c, text, 0); }

static void speech_abort(struct core *c)
{
	if (c->tts_active && c->tts_ops && c->tts_ops->say_cancel) c->tts_ops->say_cancel(c->tts_be);
	c->tts_ops = NULL;
	c->tts_be = NULL;
	c->tts_active = 0;
	c->tts_got_audio = 0;
	c->say_pending = 0;
	c->say_active = 0;
	c->say_failed = 0;
	c->tts_generation++;
	c->tts_started_ms = 0;
	if (c->answering || player_busy(c->pl)) player_stop(c->pl);
	c->answering = 0;
}

static void speech_fail(struct core *c)
{
	speech_abort(c);
	c->say_failed = 1;
	update_playing(c);
	maybe_idle(c);
}

/* No sound came from the voice that was asked: the next one says it. */
static void speech_lost(struct core *c)
{
	int i = c->speaking;
	speech_abort(c);
	voice_down(c, i);
	if (i < 0 || i + 1 >= c->nvoices || speech_from(c, i + 1) <= 0) speech_fail(c);
}

static void cb_text(void *ctx, const char *text, int final)
{
	struct core *c = ctx;
	if (c->verbose || final) fprintf(stderr, "%s: %s\n", final ? "text" : "partial", text);
	if (!c->cloud_turn) {
		if (!c->turn.open || c->turn.final) return;
		if (final) turn_text(c, text, 0);
		else if (*text) turn_send(c, c->brain, turn_words(c, "partial", text));
		return;
	}
	if (final != 1 || !*text) return;
	if (c->text_pid > 0) { kill(c->text_pid, SIGTERM); close(c->text_fd); c->text_pid = 0; }
	char *args[] = { (char *)text, NULL };
	c->text_len = 0;
	c->text_pid = run_hook(c, "on-text", args, &c->text_fd);
	if (c->text_pid <= 0) c->text_pid = 0;
}

/* printable UTF-8 that fits cap */
static int printable_utf8(const char *s, size_t cap)
{
	size_t len = strlen(s);
	if (!len || len >= cap) return 0;
	for (const unsigned char *p = (const unsigned char *)s; *p;) {
		int n = *p < 0x80 ? 0 : (*p & 0xe0) == 0xc0 && *p >= 0xc2 ? 1 :
			(*p & 0xf0) == 0xe0 ? 2 : (*p & 0xf8) == 0xf0 && *p <= 0xf4 ? 3 : -1;
		if (n < 0 || (n == 0 && (*p < 0x20 || *p == 0x7f))) return 0;
		p++;
		for (int i = 0; i < n; i++, p++)
			if ((*p & 0xc0) != 0x80) return 0;
	}
	return 1;
}

/* truncate at a character boundary */
static void utf8_copy(char *dst, size_t cap, const char *src)
{
	size_t n = strnlen(src, cap);
	if (n == cap)
		for (n = cap - 1; n && ((unsigned char)src[n] & 0xc0) == 0x80; ) n--;
	memcpy(dst, src, n);
	dst[n] = 0;
}

static void cb_speaker(void *ctx, const char *speaker_id, const char *name)
{
	struct core *c = ctx;
	if (!speaker_id || c->speaker_id[0]) return;
	if (!printable_utf8(speaker_id, sizeof c->speaker_id)) return;
	snprintf(c->speaker_id, sizeof c->speaker_id, "%s", speaker_id);
	c->speaker_name[0] = 0;
	if (name && printable_utf8(name, sizeof c->speaker_name))
		snprintf(c->speaker_name, sizeof c->speaker_name, "%s", name);
}

static void local_end(struct core *c, int cancel)
{
	if (!c->listening) return;
	c->listening = 0;
	if (!c->dialog) return;
	if (cancel) {
		c->dialog = 0;
		c->ops->end(c->be, 1);
		turn_backend_done(c, 0);
		maybe_idle(c);
	} else {
		set_state(c, ST_THINK);
		c->ops->end(c->be, 0);
	}
}

static void cb_stop_capture(void *ctx)
{
	struct core *c = ctx;
	if (!c->listening) return;
	local_end(c, 0);
	if (c->ev_fd >= 0) net_write_all(c->ev_fd, "cancel\n", 7);	/* audiod: stop streaming */
}

static void cb_audio(void *ctx, const char *codec, int rate, const void *data, size_t len)
{
	struct core *c = ctx;
	if (c->listening) return;	/* barge-in race: answer to a cancelled turn */
	if (!len) return;
	if (!c->speech_stream) {
		c->speech_stream = 1;
		snprintf(c->audio_id, sizeof c->audio_id, "lx06-speech-%llu", ++c->audio_seq);
	}
	c->answering = 1;
	if (c->tts_active) c->tts_got_audio = 1;
	set_state(c, ST_SPEAK);
	if (!strcmp(codec, "mp3")) {
		if (player_mp3(c->pl, data, len) < 0) {
			fprintf(stderr, "play: invalid MP3 answer\n");
			if (c->tts_active) speech_fail(c);
			else { c->answering = 0; c->speech_stream = 0; c->audio_id[0] = 0; maybe_idle(c); }
			return;
		}
	} else {
		player_pcm(c->pl, rate, 1, data, len / 2);
	}
	update_playing(c);
}

static void cb_audio_end(void *ctx, int error)
{
	struct core *c = ctx;
	if (c->tts_active) {
		int got = c->tts_got_audio, ok = !error && got;
		c->tts_active = 0;
		c->tts_ops = NULL;
		c->tts_be = NULL;
		c->tts_got_audio = 0;
		c->tts_started_ms = 0;
		if (!ok) {
			fprintf(stderr, "assistant: TTS ended without valid audio%s\n", error ? " (error)" : "");
			if (got) speech_fail(c);
			else speech_lost(c);
			return;
		}
		c->say_pending = 0;
		if (c->answering) { c->answering = 0; player_end(c->pl); }
		update_playing(c);
		maybe_idle(c);
		return;
	}
	c->say_pending = 0;
	if (c->answering) {
		c->answering = 0;
		if (error) player_stop(c->pl);
		else player_end(c->pl);
	}
	update_playing(c);
	maybe_idle(c);
}

/* Alerts.* and the alarm part of Speaker.SetVolume belong to lx06-alarm. */
static void forward_alarm(struct core *c, const char *name, const char *json)
{
	cJSON *m = cJSON_CreateObject(), *p = cJSON_Parse(json);
	if (!m) return;
	cJSON_AddStringToObject(m, "op", "directive");
	cJSON_AddStringToObject(m, "name", name);
	cJSON_AddItemToObject(m, "payload", p ? p : cJSON_CreateObject());
	char *s = cJSON_PrintUnformatted(m);
	cJSON_Delete(m);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", c->alarm_sock);
	if (fd < 0 || !s || connect(fd, (struct sockaddr *)&a, sizeof a) ||
	    send(fd, s, strlen(s), MSG_NOSIGNAL) < 0) {
		fprintf(stderr, "Alerts.%s: lx06-alarm unreachable\n", name);
		if (fd >= 0) close(fd);
		free(s);
		return;
	}
	struct pollfd wait = { .fd = fd, .events = POLLIN };
	char reply[2048];
	ssize_t n = poll(&wait, 1, 100) == 1 ? recv(fd, reply, sizeof reply - 1, 0) : -1;
	cJSON *result = NULL;
	if (n > 0) {
		reply[n] = 0;
		result = cJSON_Parse(reply);
	}
	cJSON *ok = cJSON_GetObjectItem(result, "ok");
	if (!cJSON_IsTrue(ok)) fprintf(stderr, "Alerts.%s: alarm executor rejected the request\n", name);
	cJSON_Delete(result);
	close(fd);
	free(s);
}

static void cache_resource_instructions(struct core *c, const char *json)
{
	cJSON *p = cJSON_Parse(json);
	const cJSON *ins;
	cJSON_ArrayForEach(ins, cJSON_GetObjectItem(p, "instructions")) {
		const cJSON *payload = cJSON_GetObjectItem(ins, "payload");
		if (!payload) payload = ins;
		const cJSON *header = cJSON_GetObjectItem(ins, "header");
		const char *ns = cJSON_GetStringValue(cJSON_GetObjectItem(header, "namespace"));
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(header, "name"));
		if (!ns) ns = cJSON_GetStringValue(cJSON_GetObjectItem(ins, "namespace"));
		if (!name) name = cJSON_GetStringValue(cJSON_GetObjectItem(ins, "name"));
		if ((ns && name && !strcmp(ns, "AudioPlayer")) ||
		    (!ns && cJSON_IsArray(cJSON_GetObjectItem(payload, "audio_items")))) {
			char *body = cJSON_PrintUnformatted(payload);
			if (body) {
				media_directive(c, name ? name : "Play", body);
				free(body);
			}
		}
	}
	cJSON_Delete(p);
}

static void cb_instruction(void *ctx, const char *ns, const char *name, const char *json)
{
	struct core *c = ctx;
	if (c->verbose) fprintf(stderr, "instruction %s.%s %s\n", ns, name, json);
	if (!c->cloud_turn) return;	/* the agent's turn: what the cloud thinks of it is not asked for */
	if (!strcmp(ns, "AudioPlayer")) { media_directive(c, name, json); return; }
	if (!strcmp(ns, "General") && !strcmp(name, "CacheResource")) {
		cache_resource_instructions(c, json);
		return;
	}
	if (!strcmp(ns, "Alerts")) { forward_alarm(c, name, json); return; }
	if (!strcmp(ns, "Speaker")) {
		cJSON *p = cJSON_Parse(json);
		const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(p, "type"));
		int alarm = type && (!strcasecmp(type, "ALARM") || !strcasecmp(type, "RING"));
		int handled = !alarm && speaker(c, name, p);
		cJSON_Delete(p);
		if (alarm) {
			if (!strcmp(name, "SetVolume")) forward_alarm(c, name, json);
			return;
		}
		if (handled) return;
	}
	if (!strcmp(ns, "SpeechRecognizer") && !strcmp(name, "ExpectSpeech")) {
		if (!c->ask.busy) c->expect_speech = 1;
		return;
	}
	if (c->ask.busy) {
		char full[96];
		snprintf(full, sizeof full, "%s.%s", ns, name);
		cJSON *m = turn_event(c, "xiaomi");
		cJSON_AddStringToObject(m, "name", full);
		cJSON_AddItemToObject(m, "payload", cJSON_Parse(json));
		turn_send(c, c->ask.client, m);
		return;
	}
	char *args[] = { (char *)ns, (char *)name, (char *)json, NULL };
	run_hook(c, "on-instruction", args, NULL);
}

static void cb_done(void *ctx, int error)
{
	struct core *c = ctx;
	if (error) fprintf(stderr, "%s: dialog failed\n", c->ops->name);
	c->dialog = 0;
	if (c->listening) {	/* the backend gave up while we were still streaming */
		c->listening = 0;
		if (c->ev_fd >= 0) net_write_all(c->ev_fd, "cancel\n", 7);
	}
	if (error) c->expect_speech = 0;
	turn_backend_done(c, error);
	maybe_idle(c);
}

/* ---- lx06-audiod ---- */

static void stop_all(struct core *c)
{
	c->listening = 0;
	if (c->dialog) { c->dialog = 0; c->ops->end(c->be, 1); }
	speech_abort(c);
	c->expect_speech = c->chimed = 0;
	c->speech_stream = 0;
	c->audio_id[0] = 0;
	update_playing(c);
	if (c->text_pid > 0) { kill(c->text_pid, SIGTERM); close(c->text_fd); c->text_pid = 0; }
	turn_stopped(c);
}

#define CHIME_RATE 24000

/* a PCM WAV file (the stock prompts are 16 kHz mono s16) */
static int load_wav(const char *path, struct clip *cl)
{
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	uint8_t h[12], ch[8];
	int rate = 0, chans = 0, bits = 0, fmt = 0, ok = -1;
	if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) goto out;
	while (fread(ch, 1, 8, f) == 8) {
		uint32_t len = ch[4] | ch[5] << 8 | ch[6] << 16 | (uint32_t)ch[7] << 24;
		if (!memcmp(ch, "fmt ", 4) && len >= 16) {
			uint8_t b[16];
			if (fread(b, 1, 16, f) != 16) goto out;
			fmt = b[0] | b[1] << 8;
			chans = b[2] | b[3] << 8;
			rate = b[4] | b[5] << 8 | b[6] << 16;
			bits = b[14] | b[15] << 8;
			fseek(f, (long)(len - 16 + (len & 1)), SEEK_CUR);
		} else if (!memcmp(ch, "data", 4)) {
			if (fmt != 1 || bits != 16 || chans < 1 || chans > 2 || rate < 8000 || len > (1u << 20)) goto out;
			size_t frames = len / (2u * (unsigned)chans);
			if (!frames || !(cl->pcm = malloc(frames * 2 * chans))) goto out;
			cl->frames = fread(cl->pcm, 2u * (unsigned)chans, frames, f);
			cl->rate = rate;
			cl->channels = chans;
			ok = cl->frames ? 0 : -1;
			if (ok) { free(cl->pcm); cl->pcm = NULL; }
			goto out;
		} else {
			fseek(f, (long)(len + (len & 1)), SEEK_CUR);
		}
	}
out:
	fclose(f);
	return ok;
}

static int load_opus(const char *path, struct clip *cl)
{
	cl->rate = 48000;
	return oggopus_decode_file(path, &cl->pcm, &cl->frames, &cl->channels);
}

/* short bell notes with a fast decay */
struct note { float hz, start, len; };
static void synth(struct core *c, struct clip *cl, const struct note *note, size_t notes, float seconds)
{
	size_t n = (size_t)(seconds * CHIME_RATE);
	float vol = (float)config_int(c->cfg, "wake.volume", 70) / 100.0f;
	if (!(cl->pcm = calloc(n, sizeof *cl->pcm))) return;
	for (size_t i = 0; i < n; i++) {
		float t = (float)i / CHIME_RATE, v = 0;
		for (size_t k = 0; k < notes; k++) {
			float u = t - note[k].start;
			if (u < 0 || u > note[k].len) continue;
			float env = (u < 0.004f ? u / 0.004f : 1.0f) * expf(-u * 14.0f);
			v += env * (sinf(2 * (float)M_PI * note[k].hz * u) + 0.25f * sinf(4 * (float)M_PI * note[k].hz * u));
		}
		v *= vol * 0.8f;
		cl->pcm[i] = (int16_t)(v > 1 ? 32767 : v < -1 ? -32767 : v * 32767);
	}
	cl->frames = n;
	cl->rate = CHIME_RATE;
	cl->channels = 1;
}

/* two notes (E6, A6): the fallback when there are no prompt files */
static void chime_synth(struct core *c)
{
	static const struct note two[] = { { 1318.5f, 0, 0.16f }, { 1760.0f, 0.09f, 0.28f } };
	synth(c, &c->clip[0], two, 2, 0.37f);
	c->nclips = c->clip[0].pcm != NULL;
}

/* wake.sound = stock (default): the stock prompts copied to wake.sound_dir ("我在", "诶", "在"; the stock
 * mipns picks one of five at random and writes it straight to the PCM, i.e. at the master volume);
 * chime: the synthesized one; none; or a path to an MP3 or WAV file */
static void chime_build(struct core *c)
{
	const char *snd = config_get(c->cfg, "wake.sound", "stock");
	if (!strcmp(snd, "none")) return;
	static const struct note one = { 1760.0f, 0, 0.16f };
	synth(c, &c->go_on, &one, 1, 0.16f);
	if (!strcmp(snd, "stock")) {
		static const char *const names[] = { "wakeup_wozai", "wakeup_ei_01", "wakeup_ei_02", "wakeup_zai_01",
						     "wakeup_zai_02" };
		const char *dir = config_get(c->cfg, "wake.sound_dir", "/data/lx06/sound");
		char path[512];
		for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
			snprintf(path, sizeof path, "%s/%s.wav", dir, names[i]);
			if (!load_wav(path, &c->clip[c->nclips])) c->nclips++;
		}
		if (c->nclips) { fprintf(stderr, "wake.sound: %d prompts from %s\n", c->nclips, dir); return; }
		fprintf(stderr, "wake.sound: no prompts in %s, using the chime\n", dir);
	} else if (strcmp(snd, "chime")) {
		size_t l = strlen(snd);
		if (l > 4 && !strcasecmp(snd + l - 4, ".wav")) {
			if (!load_wav(snd, &c->clip[0])) { c->nclips = 1; return; }
		} else {
			FILE *f = fopen(snd, "rb");
			if (f) {
				uint8_t buf[65536];
				size_t n = fread(buf, 1, sizeof buf, f);
				fclose(f);
				if (n > 0 && (c->chime_mp3 = malloc(n))) { memcpy(c->chime_mp3, buf, n); c->chime_mp3_len = n; return; }
			}
		}
		fprintf(stderr, "wake.sound %s unreadable, using the chime\n", snd);
	}
	chime_synth(c);
}

static void chime_play(struct core *c, int go_on)
{
	if (go_on && c->go_on.pcm) {
		fprintf(stderr, "wake.sound: short tone, the conversation goes on\n");
		player_pcm(c->pl, c->go_on.rate, c->go_on.channels, c->go_on.pcm, c->go_on.frames);
	} else if (c->nclips) {
		struct clip *cl = &c->clip[c->nclips > 1 ? random() % c->nclips : 0];
		player_pcm(c->pl, cl->rate, cl->channels, cl->pcm, cl->frames);
	} else if (c->chime_mp3) {
		player_mp3(c->pl, c->chime_mp3, c->chime_mp3_len);
	} else {
		return;
	}
	player_end(c->pl);
	c->chimed = 1;
}

/* ---- lx06-miot's local bus: after the app changed the volume, play the stock tone like the stock
 * mediaplayer (set_audio_volume plays common_sound/volume.opus when nothing is playing) ---- */

static void bus_send_fd(struct core *c, cJSON *m)
{
	if (c->bus_fd < 0) { cJSON_Delete(m); return; }
	char *s = cJSON_PrintUnformatted(m);
	if (s && send(c->bus_fd, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
		close(c->bus_fd);
		c->bus_fd = -1;
		c->volume = -1;
		c->bus_next_ms = now_ms() + 2000;
	}
	free(s);
	cJSON_Delete(m);
}

static void cb_ready(void *ctx) { run_hook(ctx, "on-ready", NULL, NULL); }

/* the cloud refused the aivs token (revoked by a re-pairing or reset before its renewal time): lx06-miot fetches a
 * new one (it rate-limits too), the next connection attempt reads it */
static void cb_auth_failed(void *ctx)
{
	struct core *c = ctx;
	long long now = now_ms();
	if (c->bus_fd < 0 || (c->renew_asked_ms && now - c->renew_asked_ms < 60000)) return;
	c->renew_asked_ms = now;
	fprintf(stderr, "assistant: aivs token refused, asking lx06-miot for a new one\n");
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -10);
	cJSON_AddStringToObject(m, "method", "local.renew_token");
	bus_send_fd(c, m);
}

static void bus_action_reply(struct core *c, const cJSON *id, int code)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
	cJSON *res = cJSON_AddObjectToObject(m, "result");
	cJSON_AddNumberToObject(res, "code", code);
	cJSON_AddArrayToObject(res, "out");
	bus_send_fd(c, m);
}

static void bus_notify_playing(struct core *c)
{
	if (!c->did[0] || c->bus_fd < 0) return;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "type", 6);
	cJSON_AddStringToObject(m, "method", "properties_changed");
	cJSON *a = cJSON_AddArrayToObject(m, "params"), *x = cJSON_CreateObject();
	cJSON_AddStringToObject(x, "did", c->did);
	cJSON_AddNumberToObject(x, "siid", 3);
	cJSON_AddNumberToObject(x, "piid", 1);
	cJSON_AddNumberToObject(x, "value", c->playing_state);
	cJSON_AddItemToArray(a, x);
	bus_send_fd(c, m);
}

static int playback_state(void *ctx);
static int playback_mode(void *ctx);
static int media_active(enum media_state s);
static void playback_snapshot(void *ctx, char *item, size_t size, uint32_t *position_ms);

static void update_playing(struct core *c)
{
	if (!c->answering && c->speech_stream && !player_busy(c->pl)) {
		c->speech_stream = 0;
		c->audio_id[0] = 0;
	}
	struct media_status own;
	media_player_status(c->mp, &own);
	if (c->bt.playing != (own.state == MEDIA_PLAYING)) c->bt.last = c->bt.playing;
	int now = playback_state(c);
	int mode = playback_mode(c);
	char item[33] = "";
	uint32_t position = 0;
	playback_snapshot(c, item, sizeof item, &position);
	char report_item[33];
	if (item[0]) snprintf(report_item, sizeof report_item, "%s", item);
	else snprintf(report_item, sizeof report_item, "%s", c->reported_playback_item);
	int changed = now != c->playing_state || mode != c->reported_playback_mode ||
		      strcmp(item, c->reported_playback_item);
	if (changed && c->ops && c->ops->report_playback)
		c->ops->report_playback(c->be, now, mode, report_item, position);
	if (now != c->playing_state) {
		c->playing_state = now;
		if (c->verbose) fprintf(stderr, "playing-state: %d\n", now);
		bus_notify_playing(c);
	}
	if (changed) {
		snprintf(c->reported_playback_item, sizeof c->reported_playback_item, "%s", item);
		c->reported_playback_mode = mode;
	}
}

static int playback_state(void *ctx)
{
	struct core *c = ctx;
	struct media_status st;
	media_player_status(c->mp, &st);
	if (st.state == MEDIA_PLAYING || st.state == MEDIA_LOADING) return 1;
	if (c->bt.playing) return 1;
	if (st.state == MEDIA_PAUSED) return 2;
	if (c->speech_stream && player_busy(c->pl)) return player_paused(c->pl) ? 2 : 1;
	return 0;
}

static int playback_mode(void *ctx)
{
	struct core *c = ctx;
	struct media_status st;
	media_player_status(c->mp, &st);
	return media_active(st.state) ? c->media_mode : 0;
}

static void playback_snapshot(void *ctx, char *item, size_t size, uint32_t *position_ms)
{
	struct core *c = ctx;
	if (item && size) item[0] = 0;
	struct media_status st;
	media_player_status(c->mp, &st);
	if (media_active(st.state)) {
		if (item) snprintf(item, size, "%s", st.id);
		if (position_ms) *position_ms = st.position_ms;
	} else if (c->speech_stream && player_busy(c->pl)) {
		if (item) snprintf(item, size, "%s", c->audio_id);
		if (position_ms) *position_ms = 0;
	} else if (position_ms) {
		*position_ms = 0;
	}
}

/* the play key: whatever is playing pauses, else what played last goes on */
static void toggle_playback(struct core *c)
{
	struct media_status st;
	media_player_status(c->mp, &st);
	int speech = c->speech_stream && player_busy(c->pl);
	int on = speech ? !player_paused(c->pl) : st.state == MEDIA_PLAYING || c->bt.playing;
	media_control(c, on ? "PAUSE" : "RESUME", NULL);
}

/* From the wake word to the end of the answer everything else is ducked, also while nobody speaks. The connection
 * alone makes the difference; a crash ends it too. */
static void attend(struct core *c)
{
	long long now = now_ms();
	int wanted = c->chimed || (c->state != ST_IDLE && !(c->turn.open && c->turn.silent));
	if (wanted) c->attend_until = now + ATTEND_LINGER_MS;	/* a follow-up is only a moment away */
	if (!wanted && now >= c->attend_until && c->attend_fd >= 0) { close(c->attend_fd); c->attend_fd = -1; }
	if (!wanted || c->attend_fd >= 0) return;
	static const char hello[] = "H{\"class\":\"voice\",\"name\":\"attention\"}";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	snprintf(a.sun_path, sizeof a.sun_path, "%s", config_get(c->cfg, "audio.socket", "/run/lx06/sound.sock"));
	if (fd < 0) return;
	if (connect(fd, (struct sockaddr *)&a, sizeof a) || send(fd, hello, sizeof hello - 1, MSG_NOSIGNAL) < 0 ||
	    send(fd, "A\1", 2, MSG_NOSIGNAL) < 0) {
		close(fd);
		return;
	}
	c->attend_fd = fd;
}

static void nightmode_params(struct core *c, const cJSON *p)
{
	const char *l = cJSON_GetStringValue(cJSON_GetObjectItem(p, "current_light"));
	if (l) {
		int nl = !strcmp(l, "night");
		if (!c->night_valid || nl != c->night_light) {
			c->night_light = nl;
			c->night_valid = 1;
			char *args[] = { (char *)l, (char *)state_name[c->state], NULL };
			run_hook(c, "on-nightmode", args, NULL);
		}
	}
	const cJSON *vn = cJSON_GetObjectItem(p, "volume_now");
	if (cJSON_IsNumber(vn)) c->volume = vn->valueint;
}

static void handle_bus_props(struct core *c, const cJSON *id, const cJSON *params, int set)
{
	cJSON *res = cJSON_CreateArray(), *x;
	cJSON_ArrayForEach(x, params) {
		int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid"));
		int piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid"));
		cJSON *r = cJSON_CreateObject();
		const cJSON *did = cJSON_GetObjectItem(x, "did");
		cJSON_AddItemToObject(r, "did", did ? cJSON_Duplicate(did, 1) : cJSON_CreateString(""));
		cJSON_AddNumberToObject(r, "siid", siid);
		cJSON_AddNumberToObject(r, "piid", piid);
		if (!set && siid == 3 && piid == 1) {
			cJSON_AddNumberToObject(r, "code", 0);
			cJSON_AddNumberToObject(r, "value", c->playing_state);
		} else if (!set && siid == 7 && piid == 4) {
			cJSON_AddNumberToObject(r, "code", 0);
			struct media_status media;
			media_player_status(c->mp, &media);
			const char *stream_id = c->speech_stream ? c->audio_id : media.id;
			cJSON_AddStringToObject(r, "value",
						(c->playing_state == 1 || c->playing_state == 2) ? stream_id : "");
		} else {
			cJSON_AddNumberToObject(r, "code", -4003);
		}
		cJSON_AddItemToArray(res, r);
	}
	cJSON *m = cJSON_CreateObject();
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
	cJSON_AddItemToObject(m, "result", res);
	bus_send_fd(c, m);
}

static const char *bus_action_text(const cJSON *p)
{
	const cJSON *in = cJSON_GetObjectItem(p, "in");
	const char *text = NULL;
	if (cJSON_IsArray(in)) {
		const cJSON *x;
		cJSON_ArrayForEach(x, in) {
			int piid = 1;
			const cJSON *pi = cJSON_GetObjectItem(x, "piid");
			if (cJSON_IsNumber(pi)) piid = (int)pi->valuedouble;
			else if (pi) continue;
			const cJSON *v = cJSON_IsObject(x) ? cJSON_GetObjectItem(x, "value") : x;
			if (piid == 1 && cJSON_IsString(v)) text = v->valuestring;
		}
	} else if (cJSON_IsString(in)) {
		text = in->valuestring;
	} else {
		const cJSON *v = cJSON_GetObjectItem(p, "text");
		if (!cJSON_IsString(v)) v = cJSON_GetObjectItem(p, "value");
		if (cJSON_IsString(v)) text = v->valuestring;
	}
	return text;
}

static void handle_bus_action(struct core *c, const cJSON *id, const cJSON *p)
{
	int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "siid"));
	int aiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "aiid"));
	if (siid == 7 && aiid == 1) {	/* wakeup: only success after audiod's real manual wake event */
		if (c->ev_fd < 0 || c->pending_wakeup) {
			bus_action_reply(c, id, -4004);
			return;
		}
		if (c->ev_fd >= 0 && net_write_all(c->ev_fd, "wakeup\n", 7) == 0) {
			c->pending_wakeup = cJSON_Duplicate(id, 1);
			c->pending_wakeup_until = now_ms() + 3000;
		} else {
			bus_action_reply(c, id, -4004);
		}
		return;
	}
	if (siid == 3 && (aiid == 2 || aiid == 3 || aiid == 5 || aiid == 6)) {
		static const char *const command[] = { [2] = "RESUME", [3] = "PAUSE", [5] = "PREVIOUS", [6] = "NEXT" };
		bus_action_reply(c, id, media_control(c, command[aiid], NULL) ? -4003 : 0);
		return;
	}
	if (siid == 7 && aiid == 4) {	/* custom text directive: whoever answers */
		const char *text = bus_action_text(p);
		if (!text || !*text || strlen(text) > 512) {
			bus_action_reply(c, id, -4006);
			return;
		}
		int silent = 0;		/* piid 2: silent execution */
		const cJSON *x;
		cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "in")) {
			const cJSON *v = cJSON_GetObjectItem(x, "value");
			if (cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid")) == 2)
				silent = cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valueint);
		}
		bus_action_reply(c, id, turn_app_text(c, text, silent) ? -4004 : 0);
		return;
	}
	if (siid == 7 && aiid == 3) {	/* tts: only when a real TTS provider exists */
		const char *text = bus_action_text(p);
		if (!text || !*text || strlen(text) > 512) {
			bus_action_reply(c, id, -4006);
			return;
		}
		if (c->turn.open || c->ask.busy || speech_busy(c)) {
			bus_action_reply(c, id, -4004);
			return;
		}
		int r = speech_start(c, text);
		if (r > 0) {
			bus_action_reply(c, id, 0);
		} else {
			bus_action_reply(c, id, r == 0 ? -4003 : -4004);
		}
		return;
	}
	bus_action_reply(c, id, -4003);
}

static void handle_bus_request(struct core *c, const char *method, cJSON *id, cJSON *p)
{
	if (!strcmp(method, "get_properties") || !strcmp(method, "set_properties")) {
		handle_bus_props(c, id, p, method[0] == 's');
	} else if (!strcmp(method, "action")) {
		handle_bus_action(c, id, p);
	} else if (!strcmp(method, "ubus.mediaplayer.player_get_play_status")) {
		cJSON *info = cJSON_CreateObject();
		cJSON_AddNumberToObject(info, "status", c->playing_state);
		cJSON_AddNumberToObject(info, "volume", c->volume >= 0 ? c->volume : 0);
		cJSON_AddNumberToObject(info, "loop_type", 1);
		if ((c->playing_state == 1 || c->playing_state == 2) && c->audio_id[0]) {
			cJSON *pd = cJSON_AddObjectToObject(info, "play_song_detail");
			cJSON_AddStringToObject(pd, "audio_id", c->audio_id);
			cJSON_AddNumberToObject(pd, "media_type", 0);
			cJSON_AddNumberToObject(pd, "position", 0);
			cJSON_AddNumberToObject(pd, "duration", 0);
		}
		cJSON *m = cJSON_CreateObject();
		cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
		cJSON *res = cJSON_AddObjectToObject(m, "result");
		cJSON_AddNumberToObject(res, "code", 0);
		char *s = cJSON_PrintUnformatted(info);
		cJSON_AddStringToObject(res, "info", s ? s : "{}");
		free(s);
		cJSON_Delete(info);
		bus_send_fd(c, m);
	} else if (!strcmp(method, "local.device_get") || !strcmp(method, "local.device_set") ||
		   !strncmp(method, "local.", 6)) {
		/* local notifications are events; unknown ones are ignored */
	} else {
		cJSON *m = cJSON_CreateObject();
		cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
		cJSON *e = cJSON_AddObjectToObject(m, "error");
		cJSON_AddNumberToObject(e, "code", -32601);
		cJSON_AddStringToObject(e, "message", "method not supported");
		bus_send_fd(c, m);
	}
}

#define BT_REQUEST (-6)

/* The phone's player, through lx06-bt: play pause stop next previous status. The answer has its state. */
static int bt_command(struct core *c, const char *action)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", BT_REQUEST);
	cJSON_AddStringToObject(m, "method", "ubus.mibt.media");
	cJSON_AddStringToObject(cJSON_AddObjectToObject(m, "params"), "action", action);
	bus_send_fd(c, m);
	return c->bus_fd >= 0 ? 0 : -1;
}

static void bt_media(struct core *c, const cJSON *state)
{
	const cJSON *playing = cJSON_GetObjectItem(state, "playing");
	if (!cJSON_IsBool(playing)) return;	/* lx06-bt is not there */
	c->bt.playing = cJSON_IsTrue(playing);
	c->bt.control = cJSON_IsTrue(cJSON_GetObjectItem(state, "control"));
	update_playing(c);
}

static void bus_connect(struct core *c)
{
	const char *path = config_get(c->cfg, "miot.socket", "/run/lx06/miot.sock");
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	c->bus_next_ms = now_ms() + 5000;
	if (strlen(path) >= sizeof a.sun_path || access(path, F_OK)) return;
	strcpy(a.sun_path, path);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) return;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return; }
	c->bus_fd = fd;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -1);
	cJSON_AddStringToObject(m, "method", "local.register");
	cJSON *rp = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(rp, "name", "assistant");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(rp, "siids"), cJSON_CreateNumber(3));
	cJSON_AddItemToArray(cJSON_GetObjectItem(rp, "siids"), cJSON_CreateNumber(7));
	cJSON_AddItemToArray(cJSON_AddArrayToObject(rp, "methods"),
			      cJSON_CreateString("ubus.mediaplayer.player_get_play_status"));
	cJSON_AddItemToArray(cJSON_AddArrayToObject(rp, "actions"), cJSON_CreateString("7.4"));
	bus_send_fd(c, m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -2);
	cJSON_AddStringToObject(m, "method", "local.status");
	bus_send_fd(c, m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -3);
	cJSON_AddStringToObject(m, "method", "local.device_get");
	cJSON *gp = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(gp, "siid", 2);
	cJSON_AddNumberToObject(gp, "piid", 1);
	bus_send_fd(c, m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -4);
	cJSON_AddStringToObject(m, "method", "local.nightmode_get");
	bus_send_fd(c, m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -5);
	cJSON_AddStringToObject(m, "method", "local.subscribe");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(cJSON_AddObjectToObject(m, "params"), "events"),
			     cJSON_CreateString("local.bt_media"));
	bus_send_fd(c, m);
	bt_command(c, "status");
	if (c->verbose) fprintf(stderr, "miot bus connected\n");
}

static void bus_read(struct core *c)
{
	static char buf[65536];
	ssize_t r = recv(c->bus_fd, buf, sizeof buf - 1, MSG_DONTWAIT);
	if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
		close(c->bus_fd);
		c->bus_fd = -1;
		c->volume = -1;
		c->bt.playing = c->bt.control = 0;
		c->bus_next_ms = now_ms() + 2000;
		return;
	}
	if (r < 0) return;
	buf[r] = 0;
	cJSON *m = cJSON_Parse(buf);
	if (!m) return;
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *id = cJSON_GetObjectItem(m, "id");
	cJSON *p = cJSON_GetObjectItem(m, "params");
	if (!method && cJSON_IsNumber(id)) {
		int iid = id->valueint;
		cJSON *res = cJSON_GetObjectItem(m, "result");
		if (iid == -2) {
			const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(res, "did"));
			if (did) snprintf(c->did, sizeof c->did, "%s", did);
		} else if (iid == -3) {
			const cJSON *v = cJSON_GetObjectItem(res, "value");
			if (cJSON_IsNumber(v)) c->volume = v->valueint;
		} else if (iid == -4) {
			nightmode_params(c, res);
		} else if (iid == BT_REQUEST) {
			bt_media(c, res);
		}
	} else if (method && !strcmp(method, "local.event")) {
		const char *what = cJSON_GetStringValue(cJSON_GetObjectItem(p, "method"));
		if (what && !strcmp(what, "local.bt_media")) bt_media(c, cJSON_GetObjectItem(p, "params"));
	} else if (method && !strcmp(method, "local.volume")) {
		cJSON *v = cJSON_GetObjectItem(p, "volume");
		if (cJSON_IsNumber(v)) {
			char vs[16];
			snprintf(vs, sizeof vs, "%d", v->valueint);
			char *args[] = { vs, NULL };
			c->volume = v->valueint;
			run_hook(c, "on-volume", args, NULL);
		}
		if (!cJSON_IsFalse(cJSON_GetObjectItem(p, "remote")) && c->vol_tone.frames && c->state == ST_IDLE &&
		    !player_busy(c->pl)) {
			player_pcm(c->pl, c->vol_tone.rate, c->vol_tone.channels, c->vol_tone.pcm, c->vol_tone.frames);
			player_end(c->pl);
		}
	} else if (method && !strcmp(method, "local.nightmode")) {
		nightmode_params(c, p);
	} else if (method && !strcmp(method, "local.play_toggle")) {
		toggle_playback(c);
	} else if (method && id) {
		handle_bus_request(c, method, id, p);
	}
	cJSON_Delete(m);
}

#include "media.c"
#include "settings.c"
#include "turn.c"

static void on_event(struct core *c, char *line)
{
	if (c->verbose) fprintf(stderr, "audiod: %s\n", line);
	int muted;
	if (sscanf(line, "mute %d", &muted) == 1) { c->mic_muted = muted != 0; return; }
	char kind[16] = "";
	float angle = -1, score = 0;
	long long start = 0, end = 0;
	if (sscanf(line, "%15s angle=%f score=%f start=%lld end=%lld", kind, &angle, &score, &start, &end) >= 1 &&
	    !strcmp(kind, "wakeup")) {	/* a "suspect" is no wake-up */
		/* a new utterance follows on the asr socket */
		int manual = score == 0 && start == 0 && end == 0;
		snprintf(c->wake_kind, sizeof c->wake_kind, "%s", manual ? "manual" : kind);
		c->wake.kind = c->wake_kind;
		c->wake.score = score;
		c->wake.angle = angle;
		c->wake.wake_samples = manual ? 0 : (int)((end - start + 1) * 160);
		if (manual && c->pending_wakeup) {
			bus_action_reply(c, c->pending_wakeup, 0);
			cJSON_Delete(c->pending_wakeup);
			c->pending_wakeup = NULL;
		}
		/* barge in now and acknowledge */
		if (!manual) c->next_follow_up = c->next_xiaomi = 0;
		turn_end(c, "new wake word");
		stop_all(c);
		chime_play(c, c->next_follow_up || c->next_xiaomi);	/* sleep/night mode lowers the volume; it must not make wake-up silent */
		return;
	}
	if (!strcmp(line, "vad begin")) c->heard_voice = 1;
	else if (!strcmp(line, "vad cancel") || (!strcmp(line, "vad timeout") && !c->heard_voice)) local_end(c, 1);
	/* vad end / timeout: the asr connection closes, handled there */
}

static void connect_audiod(struct core *c)
{
	char p[256];
	if (c->ev_fd < 0) {
		snprintf(p, sizeof p, "%s/event", c->sockdir);
		if ((c->ev_fd = net_connect_unix(p)) >= 0) { net_nonblock(c->ev_fd, 1); c->ev_len = 0; }
	}
	if (c->asr_fd < 0 && c->ev_fd >= 0) {
		snprintf(p, sizeof p, "%s/asr", c->sockdir);
		if ((c->asr_fd = net_connect_unix(p)) >= 0) net_nonblock(c->asr_fd, 1);
	}
	if (c->ev_fd < 0 || c->asr_fd < 0) c->next_connect_ms = now_ms() + 2000;
}

static void read_events(struct core *c)
{
	ssize_t n = read(c->ev_fd, c->ev_buf + c->ev_len, sizeof c->ev_buf - 1 - c->ev_len);
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
		fprintf(stderr, "audiod: event connection lost\n");
		close(c->ev_fd);
		c->ev_fd = -1;
		c->next_connect_ms = now_ms() + 1000;
		return;
	}
	if (n < 0) return;
	c->ev_len += n;
	c->ev_buf[c->ev_len] = 0;
	char *s = c->ev_buf, *nl;
	while ((nl = strchr(s, '\n'))) {
		*nl = 0;
		on_event(c, s);
		s = nl + 1;
	}
	c->ev_len -= s - c->ev_buf;
	memmove(c->ev_buf, s, c->ev_len);
	if (c->ev_len == sizeof c->ev_buf - 1) c->ev_len = 0;	/* overlong line */
}

static void read_asr(struct core *c)
{
	static int16_t buf[4096];
	static uint8_t odd[1];
	static int has_odd;
	ssize_t n = read(c->asr_fd, (uint8_t *)buf + has_odd, sizeof buf - has_odd);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
	if (n <= 0) {	/* end of the utterance (or audiod went away): wait for the next one */
		close(c->asr_fd);
		c->asr_fd = -1;
		c->asr_used = 0;
		has_odd = 0;
		local_end(c, 0);
		connect_audiod(c);
		return;
	}
	if (has_odd) ((uint8_t *)buf)[0] = odd[0];
	n += has_odd;
	has_odd = n & 1;
	if (has_odd) odd[0] = ((uint8_t *)buf)[n - 1];
	if (!c->listening && c->asr_used) return;	/* tail of an utterance we already ended */
	if (!c->listening) {	/* first audio of a new utterance */
		int follow_up = c->next_follow_up, xiaomi = c->next_xiaomi;
		c->next_follow_up = c->next_xiaomi = 0;
		c->asr_used = 1;
		turn_end(c, "new utterance");
		if (!c->chimed) stop_all(c);	/* else on_event already did, and the chime keeps playing */
		c->chimed = 0;
		if (!c->wake.kind) { c->wake = (struct wake_info){ .kind = "manual", .angle = -1 }; }
		c->heard_voice = 0;
		c->listening = 1;
		c->speaker_id[0] = c->speaker_name[0] = 0;
		set_state(c, ST_LISTEN);
		c->cloud_turn = !brain_ready(c) || xiaomi;
		if (c->ops->set_turn_asr_only) c->ops->set_turn_asr_only(c->be, !c->cloud_turn);
		if (c->ops->begin(c->be, &c->wake)) {
			fprintf(stderr, "%s: cannot start a turn\n", c->ops->name);
			c->listening = 0;
			net_write_all(c->ev_fd, "cancel\n", 7);
			set_state(c, ST_IDLE);
			return;
		}
		c->dialog = 1;
		c->wake.kind = NULL;
		if (!c->cloud_turn) turn_start(c, 0, follow_up);
	}
	if (c->ops->audio(c->be, buf, n / 2)) {
		fprintf(stderr, "%s: audio upload failed\n", c->ops->name);
		stop_all(c);
		turn_end(c, "recognition failed");
		net_write_all(c->ev_fd, "cancel\n", 7);
		maybe_idle(c);
	}
}

static void read_text_hook(struct core *c)
{
	ssize_t n = read(c->text_fd, c->text_out + c->text_len, sizeof c->text_out - 1 - c->text_len);
	if (n > 0) { c->text_len += n; if (c->text_len < sizeof c->text_out - 1) return; }
	else if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
	close(c->text_fd);
	c->text_pid = 0;
	c->text_out[c->text_len] = 0;
	while (c->text_len && (c->text_out[c->text_len - 1] == '\n' || c->text_out[c->text_len - 1] == ' '))
		c->text_out[--c->text_len] = 0;
	if (c->text_len) {
		if (c->verbose) fprintf(stderr, "say: %s\n", c->text_out);
		int r = speech_start(c, c->text_out);
		if (r == 0) fprintf(stderr, "no TTS for the answer (set wyoming.tts)\n");
		else if (r < 0) fprintf(stderr, "%s: say failed\n", c->ops->name);
	}
	maybe_idle(c);
}

/* -L: stderr goes to syslog, one message per line (the daemon has no terminal). fd 2 becomes a pipe that a
 * thread drains, so every fprintf(stderr) in every module follows without touching them. */
static void *log_thread(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char line[512], buf[256];
	size_t len = 0;
	ssize_t n;
	while ((n = read(fd, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)) {
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] != '\n') {
				if (len < sizeof line - 1) line[len++] = buf[i];
				continue;
			}
			line[len] = 0;
			syslog(LOG_INFO, "%s", line);
			len = 0;
		}
	}
	return NULL;
}

static void log_to_syslog(void)
{
	int p[2];
	pthread_t t;
	if (pipe(p)) return;
	openlog("lx06-assistant", LOG_PID, LOG_DAEMON);
	if (pthread_create(&t, NULL, log_thread, (void *)(intptr_t)p[0])) { close(p[0]); close(p[1]); return; }
	pthread_detach(t);
	dup2(p[1], 2);
	close(p[1]);
}

static void usage(void)
{
	fprintf(stderr, "usage: lx06-assistant [-c conf] [-b backend] [-v] [-W] [-L]\n"
			"  -W  start one turn right away (as if woken), for testing\n"
			"  -L  log to syslog instead of stderr\n"
			"  -R  renew the aivs token from the device cloud now and exit\n"
			"  -Q text  send one silent text turn to the aivs cloud, print its directives and exit\n");
	exit(2);
}


/* -Q: one silent text turn on a private AIVS connection, for probing what the cloud executes. */
static int query_done;
static void q_text(void *ctx, const char *text, int final) { (void)ctx; fprintf(stderr, "query: text%s: %s\n", final ? " (final)" : "", text); }
static void q_stop(void *ctx) { (void)ctx; }
static void q_audio(void *ctx, const char *codec, int rate, const void *data, size_t len) { (void)ctx; (void)codec; (void)rate; (void)data; (void)len; }
static void q_audio_end(void *ctx, int error) { (void)ctx; (void)error; }
static void q_instruction(void *ctx, const char *ns, const char *name, const char *json)
{
	(void)ctx;
	fprintf(stderr, "query: %s.%s %.1500s\n", ns, name, json);
}
static void q_done(void *ctx, int error) { (void)ctx; fprintf(stderr, "query: done (%d)\n", error); query_done = 1; }

static int query_once(struct config *cfg, const char *text)
{
	struct backend_cb cb = { .text = q_text, .stop_capture = q_stop, .audio = q_audio, .audio_end = q_audio_end,
				 .instruction = q_instruction, .done = q_done };
	void *be = backend_aivs.create(cfg, &cb);
	if (!be || aivs_query(be, text, 1)) {
		fprintf(stderr, "query: aivs unavailable\n");
		if (be) backend_aivs.destroy(be);
		return 1;
	}
	for (long long end = now_ms() + 10000; !query_done && now_ms() < end;) {
		struct pollfd pf[4];
		int n = backend_aivs.fds(be, pf, 4);
		poll(pf, n, 200);
		backend_aivs.handle(be, pf, n);
	}
	backend_aivs.destroy(be);
	return query_done ? 0 : 1;
}

int main(int argc, char **argv)
{
	const char *conf = "/etc/lx06/assistant.conf", *bname = NULL;
	int verbose = 0, manual = 0, renew = 0, o;
	const char *query = NULL;
	while ((o = getopt(argc, argv, "c:b:vWLRQ:")) != -1) {
		switch (o) {
		case 'c': conf = optarg; break;
		case 'b': bname = optarg; break;
		case 'W': manual = 1; break;
		case 'v': verbose++; break;
		case 'L': log_to_syslog(); break;
		case 'R': renew = 1; break;
		case 'Q': query = optarg; break;
		default: usage();
		}
	}
	struct config *cfg = config_load(conf);
	if (renew) {
		int r = ot_renew(cfg);
		config_free(cfg);
		return r ? 1 : 0;
	}
	if (query) {
		int r = query_once(cfg, query);
		config_free(cfg);
		return r;
	}
	if (!bname) bname = config_get(cfg, "backend", "aivs");
	static const struct backend_ops *const all[] = { &backend_aivs, &backend_wyoming };
	const struct backend_ops *ops = NULL;
	for (size_t i = 0; i < sizeof all / sizeof *all; i++)
		if (!strcmp(all[i]->name, bname)) ops = all[i];
	if (!ops) { fprintf(stderr, "unknown backend %s\n", bname); return 1; }

	long long first_audio_timeout = config_int(cfg, "tts.first_audio_timeout_ms", 10000);
	if (first_audio_timeout < 100) first_audio_timeout = 100;
	const char *brain = config_get(cfg, "brain", "xiaomi");
	if (strcmp(brain, "agent") && strcmp(brain, "xiaomi")) fprintf(stderr, "brain: unknown '%s', using xiaomi\n", brain);
	struct core c = {
		.cfg = cfg, .conf = conf, .ops = ops, .verbose = verbose || config_int(cfg, "verbose", 0),
		.tts_first_timeout_ms = first_audio_timeout, .brain_agent = !strcmp(brain, "agent"),
		.sockdir = config_get(cfg, "audiod.dir", "/run/lx06-audiod"),
		.hookdir = config_get(cfg, "hook.dir", "/etc/lx06-assistant"),
		.alarm_sock = config_get(cfg, "alarm.socket", "/run/lx06/alarm.sock"),
		.ev_fd = -1, .asr_fd = -1, .text_fd = -1, .state = ST_IDLE, .bus_fd = -1, .attend_fd = -1, .volume = -1,
		.night_light = -1, .srv = -1, .cl = { -1, -1, -1, -1 }, .brain = -1, .cloud_turn = 1,
	};
	struct backend_cb cb = {
		.ctx = &c, .text = cb_text, .speaker = cb_speaker, .stop_capture = cb_stop_capture, .audio = cb_audio,
		.audio_end = cb_audio_end, .instruction = cb_instruction, .done = cb_done,
		.playback_state = playback_state, .playback_mode = playback_mode,
		.playback_snapshot = playback_snapshot, .ready = cb_ready, .auth_failed = cb_auth_failed,
	};
	c.cb = &cb;
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (!(c.pl = player_new(config_get(cfg, "audio.socket", "/run/lx06/sound.sock"), "voice"))) return 1;
	c.mp = media_player_new(config_get(cfg, "audio.socket", "/run/lx06/sound.sock"));
	if (!c.mp) fprintf(stderr, "media: player unavailable\n");
	srandom((unsigned)time(NULL) ^ (unsigned)getpid());
	chime_build(&c);
	{	/* volume.sound: stock (volume.opus in wake.sound_dir, from the stock /usr/share/common_sound), none, or a
		 * path to an Ogg Opus / WAV file */
		const char *vs = config_get(cfg, "volume.sound", "stock");
		char path[512];
		if (!strcmp(vs, "stock"))
			snprintf(path, sizeof path, "%s/volume.opus", config_get(cfg, "wake.sound_dir", "/data/lx06/sound"));
		else
			snprintf(path, sizeof path, "%s", vs);
		size_t l = strlen(path);
		if (strcmp(vs, "none") && (l > 4 && !strcasecmp(path + l - 4, ".wav") ? load_wav(path, &c.vol_tone)
										     : load_opus(path, &c.vol_tone)))
			fprintf(stderr, "volume.sound: %s unreadable, no volume tone\n", path);
	}
	/* token renewal when the device-cloud identity is there (and the backend needs a token); lx06-miot does
	 * it on its cloud session when installed */
	c.ot_on = !strcmp(ops->name, "aivs") && config_int(cfg, "ot.enable", access("/usr/sbin/lx06-miot", X_OK) != 0) &&
		  access(config_get(cfg, "ot.identity", "/data/lx06/ot.id"), R_OK) == 0;
	c.ot_backoff = 60;
	if (c.ot_on) c.ot_next = time(NULL) + ot_renew_in(cfg);
	if (!(c.be = ops->create(cfg, &cb))) { fprintf(stderr, "%s: cannot start\n", ops->name); return 1; }
	voices_build(&c);
	c.srv = turn_listen(config_get(cfg, "assistant.socket", "/run/lx06/assistant.sock"));
	fprintf(stderr, "lx06-assistant: backend %s, voice %s, brain %s\n", ops->name, c.nvoices ? c.voice[0].ops->name : "none",
		c.brain_agent ? "agent" : "xiaomi");
	connect_audiod(&c);

	while (!quit) {
		/* -W: once audiod is there (before poll, which may sleep until the next keepalive) */
		if (manual && c.ev_fd >= 0 && c.asr_fd >= 0) { manual = 0; net_write_all(c.ev_fd, "wakeup\n", 7); }
		struct pollfd p[MAX_PFD];
		int n = 0, ev_i = -1, asr_i = -1, pl_i, tx_i = -1, media_i = -1;
		int srv_i = n;		/* poll ignores negative descriptors */
		p[n++] = (struct pollfd){ .fd = c.srv, .events = POLLIN };
		for (int i = 0; i < MAX_CLIENTS; i++) p[n++] = (struct pollfd){ .fd = c.cl[i], .events = POLLIN };
		if (c.mp && media_player_fd(c.mp) >= 0) {
			media_i = n;
			p[n++] = (struct pollfd){ .fd = media_player_fd(c.mp), .events = POLLIN };
		}
		if (c.ev_fd >= 0) { ev_i = n; p[n++] = (struct pollfd){ .fd = c.ev_fd, .events = POLLIN }; }
		if (c.asr_fd >= 0) { asr_i = n; p[n++] = (struct pollfd){ .fd = c.asr_fd, .events = POLLIN }; }
		pl_i = n;
		p[n++] = (struct pollfd){ .fd = player_fd(c.pl), .events = POLLIN };
		if (c.text_pid > 0) { tx_i = n; p[n++] = (struct pollfd){ .fd = c.text_fd, .events = POLLIN }; }
		int bus_i = -1;
		if (c.bus_fd >= 0) { bus_i = n; p[n++] = (struct pollfd){ .fd = c.bus_fd, .events = POLLIN }; }
		int nb = n;
		n += ops->fds(c.be, p + n, MAX_PFD - n);
		int nt = n;
		int vat[4];	/* where the descriptors of each voice begin; the last is the trial's */
		for (int i = 0; i < 4; i++) {
			struct voice *v = i < 3 ? &c.voice[i] : &c.trial;
			vat[i] = n;
			if (v->be && v->be != c.be) n += v->ops->fds(v->be, p + n, MAX_PFD - n);
		}

		int timeout = ops->timeout_ms(c.be);
		int due = turn_timeout(&c);
		if (due >= 0 && (timeout < 0 || due < timeout)) timeout = due;
		if (c.ev_fd < 0 || c.asr_fd < 0) {
			int t = (int)(c.next_connect_ms - now_ms());
			if (t < 0) t = 0;
			if (timeout < 0 || t < timeout) timeout = t;
		}
		if (c.bus_fd < 0) {
			int t = (int)(c.bus_next_ms - now_ms());
			if (t < 0) t = 0;
			if (timeout < 0 || t < timeout) timeout = t;
		}
		attend(&c);
		if (c.attend_fd >= 0) {
			int t = (int)(c.attend_until - now_ms());
			if (t < 0) t = 0;
			if (timeout < 0 || t < timeout) timeout = t;
		}
		if (poll(p, n, timeout) < 0 && errno != EINTR) break;
		pid_t w;
		int st;
		while ((w = waitpid(-1, &st, WNOHANG)) > 0) {
			if (w != c.ot_pid) continue;
			c.ot_pid = 0;
			if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
				c.ot_backoff = 60;
				c.ot_next = time(NULL) + ot_renew_in(cfg);
			} else {
				c.ot_next = time(NULL) + c.ot_backoff;
				if (c.ot_backoff < 3600) c.ot_backoff *= 2;
			}
		}
		if (c.ot_on && !c.ot_pid && time(NULL) >= c.ot_next && net_clock_set()) {
			fflush(NULL);
			if ((c.ot_pid = fork()) == 0) _exit(ot_renew(cfg) ? 1 : 0);
			if (c.ot_pid < 0) { c.ot_pid = 0; c.ot_next = time(NULL) + c.ot_backoff; }
		}

		if (media_i >= 0 && p[media_i].revents) media_tick(&c);
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (p[srv_i + 1 + i].revents) turn_read(&c, i);
		if (p[srv_i].revents) turn_accept(&c);
		if (ev_i >= 0 && p[ev_i].revents) read_events(&c);	/* events first: wake info precedes audio */
		if (asr_i >= 0 && p[asr_i].revents && c.asr_fd == p[asr_i].fd) read_asr(&c);
		if (p[pl_i].revents) { player_ack(c.pl); update_playing(&c); maybe_idle(&c); }
		update_playing(&c);
		if (c.pending_wakeup && now_ms() >= c.pending_wakeup_until) {
			bus_action_reply(&c, c.pending_wakeup, -4004);
			cJSON_Delete(c.pending_wakeup);
			c.pending_wakeup = NULL;
		}
		if (tx_i >= 0 && p[tx_i].revents && c.text_pid > 0) read_text_hook(&c);
		if (bus_i >= 0 && p[bus_i].revents && c.bus_fd == p[bus_i].fd) bus_read(&c);
		if (c.bus_fd < 0 && now_ms() >= c.bus_next_ms) bus_connect(&c);
		ops->handle(c.be, p + nb, nt - nb);
		for (int i = 0; i < 4; i++) {
			struct voice *v = i < 3 ? &c.voice[i] : &c.trial;
			if (v->be && v->be != c.be) v->ops->handle(v->be, p + vat[i], (i < 3 ? vat[i + 1] : n) - vat[i]);
		}
		ops->tick(c.be);
		if ((c.ev_fd < 0 || c.asr_fd < 0) && now_ms() >= c.next_connect_ms) connect_audiod(&c);
		turn_tick(&c);
		media_tick(&c);
		media_watch(&c);
	}
	stop_all(&c);
	trial_end(&c);
	for (int i = 0; i < c.nvoices; i++) if (c.voice[i].be != c.be) c.voice[i].ops->destroy(c.voice[i].be);
	ops->destroy(c.be);
	free(c.say_text);
	cJSON_Delete(c.media_pending);
	media_player_free(c.mp);
	player_free(c.pl);
	for (int i = 0; i < c.nclips; i++) free(c.clip[i].pcm);
	free(c.go_on.pcm);
	free(c.vol_tone.pcm);
	if (c.bus_fd >= 0) close(c.bus_fd);
	if (c.attend_fd >= 0) close(c.attend_fd);
	cJSON_Delete(c.pending_wakeup);
	free(c.chime_mp3);
	config_free(cfg);
	return 0;
}
