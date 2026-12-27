/* aivs backend: Xiaomi's speech cloud, natively (the role of the stock mico_aivs_lab + libaivs_sdk).
 *
 * Transport: wss://speech.ai.xiaomi.com/speech/v1.0/longaccess. The stock SDK talks plain ws:// to an
 * HTTP-DNS resolved IP and encrypts everything itself ("lite-crypt": RSA-wrapped AES-128-CBC key, IV =
 * md5(Date)); over wss:// it skips that and relies on TLS, which is what we do.
 *
 *   -> Authorization: MIOT-TOKEN-V1 app_id:<app>,session_id:<s>,token:<t>,device_id:<dev>
 *   <- Settings.ConnectionChallenge{challenge}   -> Settings.ConnectionChallengeAck{challenge_md5: md5hex}
 *   -> Settings.GlobalConfig (asr opus 16k, tts stream mp3, client_info)
 * a turn:
 *   -> SpeechWakeup.Wakeup + wake word audio + SpeechWakeup.WakeupStreamFinished   (not for follow-ups)
 *   -> SpeechRecognizer.Recognize{context} + query audio
 *   <- SpeechRecognizer.RecognizeResult{is_final, results[0].text} ...
 *   <- SpeechRecognizer.StopCapture (cloud VAD) -> System.Ack, rest of the audio, RecognizeStreamFinished
 *   <- SpeechSynthesizer.Speak + binary MP3 messages + SpeakStream{text}... + FinishSpeakStream
 *   <- other directives (Speaker.*, AudioPlayer.*, ...)   <- Dialog.Finish
 * Audio upstream: binary messages of [u16 big-endian length][opus packet]..., 20 ms packets, 60 ms per message.
 * A turn for the local agent (set_turn_asr_only) adds Execution.RequestControl{disabled:[NLP,TTS]}: recognition only, the core answers.
 * a text turn (stock mibrain_service nlp_text -> mico_aivs_lab -> libaivs_sdk aivs::Nlp::Request):
 *   -> Nlp.Request{query} + the Recognize context; silent adds RequestControl{disabled:[TTS]}
 *   <- the same directives as a spoken turn ... Dialog.Finish
 *
 * Credentials (private, never in the image): aivs.identity is a key = value file with device_id, miot_did,
 * sn, bind_id (else mina.identity device_id) and optionally app_id; token and session id come from aivs.token_file / aivs.session_file,
 * re-read on every connect (kept fresh by the device-cloud client).
 */
#include <cjson/cJSON.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <opus/opus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "backend.h"
#include "net.h"
#include "ws.h"

#define FRAME 320			/* 20 ms at 16 kHz */
#define FRAMES_PER_MSG 3
#define PING_MS 30000

struct aivs {
	const struct backend_cb *cb;
	const struct config *cfg;
	struct config *id;
	const char *url, *ca, *ua, *app_id;
	int turn_asr_only, volume, bitrate;

	struct ws *ws;
	int broken;			/* drop the connection after the current read */
	long long next_ping, next_retry;
	int retry_ms, clock_warned;
	int debug;			/* aivs.debug: log incoming messages in full (they can carry personal data) */

	/* the current turn */
	int active, capturing, wake_left, recognizing, speaking, stopped, alarm_request;
	int say_active, say_speaking;
	char dialog[33];		/* header id of every event of the turn = dialog_id of its directives */
	char say_dialog[33];		/* isolated text synthesis request (op "say") */
	OpusEncoder *enc;
	int16_t pend[FRAME];
	int npend;
	uint8_t pkt[FRAMES_PER_MSG * (2 + 1276)];
	int pkt_len, pkt_frames;
};

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void new_id(char out[33])
{
	uint8_t r[16];
	RAND_bytes(r, sizeof r);
	for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", r[i]);
}

static int read_line(const char *path, char *out, size_t n)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	int ok = fgets(out, (int)n, f) != NULL;
	fclose(f);
	if (!ok) return -1;
	out[strcspn(out, "\r\n")] = 0;
	return *out ? 0 : -1;
}

/* ---- events ---- */

/* id: the turn's dialog id, or NULL for a fresh one (settings, acks) */
static cJSON *event(const char *ns, const char *name, const char *id)
{
	char fresh[33];
	if (!id) { new_id(fresh); id = fresh; }
	cJSON *e = cJSON_CreateObject(), *h = cJSON_AddObjectToObject(e, "header");
	cJSON_AddStringToObject(h, "id", id);
	cJSON_AddStringToObject(h, "name", name);
	cJSON_AddStringToObject(h, "namespace", ns);
	cJSON_AddObjectToObject(e, "payload");
	return e;
}

static int send_event(struct aivs *a, cJSON *e)
{
	char *s = cJSON_PrintUnformatted(e);
	cJSON_Delete(e);
	if (!s) return -1;
	int r = a->ws ? ws_send(a->ws, WS_TEXT, s, strlen(s)) : -1;
	if (r) a->broken = 1;
	free(s);
	return r;
}

static void ctx_add(cJSON *ctx, const char *ns, const char *name, cJSON *payload)
{
	cJSON *c = cJSON_CreateObject(), *h = cJSON_AddObjectToObject(c, "header");
	cJSON_AddStringToObject(h, "namespace", ns);
	cJSON_AddStringToObject(h, "name", name);
	cJSON_AddItemToObject(c, "payload", payload);
	cJSON_AddItemToArray(ctx, c);
}

static int send_global_config(struct aivs *a)
{
	cJSON *e = event("Settings", "GlobalConfig", NULL), *p = cJSON_GetObjectItem(e, "payload");
	cJSON *asr = cJSON_AddObjectToObject(p, "asr"), *fmt = cJSON_AddObjectToObject(asr, "format");
	cJSON_AddNumberToObject(fmt, "bits", 16);
	cJSON_AddNumberToObject(fmt, "channel", 1);
	cJSON_AddStringToObject(fmt, "codec", "OPUS");
	cJSON_AddNumberToObject(fmt, "rate", 16000);
	cJSON_AddStringToObject(asr, "lang", "zh-CN");
	cJSON_AddBoolToObject(asr, "partial_result", 1);
	cJSON_AddBoolToObject(asr, "vad", 0);
	cJSON *ci = cJSON_AddObjectToObject(p, "client_info");
	/* bind_id is the mina device ID; an identity rebuilt from unifykey has none, take the current one */
	const char *bind = config_get(a->id, "bind_id", "");
	struct config *mina = *bind ? NULL : config_load(config_get(a->cfg, "mina.identity", "/data/lx06/mina.id"));
	if (mina) bind = config_get(mina, "device_id", "");
	cJSON_AddStringToObject(ci, "bind_id", bind);
	config_free(mina);
	cJSON_AddNumberToObject(ci, "capabilities_version", 5);
	cJSON_AddStringToObject(ci, "device_id", config_get(a->id, "device_id", ""));
	cJSON_AddStringToObject(ci, "miot_did", config_get(a->id, "miot_did", ""));
	cJSON_AddStringToObject(ci, "sn", config_get(a->id, "sn", ""));
	cJSON *loc = cJSON_AddObjectToObject(p, "locale");
	cJSON_AddItemToObject(loc, "langs", cJSON_CreateStringArray((const char *[]){ "zh-CN" }, 1));
	cJSON_AddStringToObject(loc, "location", "CN");
	cJSON_AddStringToObject(loc, "region", "MAINLAND");
	cJSON *sdk = cJSON_AddObjectToObject(p, "sdk");
	cJSON_AddStringToObject(sdk, "lang", "CPP");
	cJSON_AddNumberToObject(sdk, "version", 2012009);
	cJSON *tts = cJSON_AddObjectToObject(p, "tts");
	cJSON_AddStringToObject(tts, "audio_type", "STREAM");
	cJSON_AddStringToObject(tts, "codec", "MP3");
	cJSON_AddStringToObject(tts, "lang", "zh-CN");
	cJSON_AddStringToObject(tts, "vendor", config_get(a->cfg, "aivs.tts_vendor", "AiNiRobot"));
	return send_event(a, e);
}

static int send_wakeup(struct aivs *a, const struct wake_info *wi)
{
	cJSON *e = event("SpeechWakeup", "Wakeup", a->dialog), *p = cJSON_GetObjectItem(e, "payload");
	cJSON_AddObjectToObject(p, "acoustic_info");
	cJSON *m = cJSON_AddObjectToObject(p, "audio_meta");
	cJSON_AddNumberToObject(m, "channel", 1);
	cJSON_AddStringToObject(m, "codec", "opus");
	cJSON_AddNumberToObject(m, "duration_in_ms", 0);
	cJSON_AddNumberToObject(m, "rate", 16000);
	cJSON_AddStringToObject(m, "type", "");
	cJSON_AddBoolToObject(p, "enable_natural_record_v2", 1);
	cJSON_AddBoolToObject(p, "recognize_followed", 1);
	cJSON_AddBoolToObject(p, "recognize_voice_print", 1);
	cJSON *w = cJSON_AddObjectToObject(p, "wakeup_info");
	cJSON_AddStringToObject(w, "type", "wakeup_real");
	cJSON_AddStringToObject(w, "vendor", "xiaomi");
	cJSON_AddStringToObject(w, "word", config_get(a->cfg, "aivs.wake_word", "小爱同学"));
	(void)wi;
	return send_event(a, e);
}

/* Shared context of a turn: dialog/request/device state, optionally with recognition-side controls. */
static void turn_context(struct aivs *a, cJSON *ctx, int follow_up)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddBoolToObject(o, "continuous_dialog", follow_up);
	cJSON_AddBoolToObject(o, "is_interruptable", 1);
	ctx_add(ctx, "Dialog", "DialogState", o);
	o = cJSON_CreateObject();
	cJSON_AddBoolToObject(o, "is_init_wakeup", !follow_up);
	cJSON_AddStringToObject(o, "tts_vendor", config_get(a->cfg, "aivs.tts_vendor", "AiNiRobot"));
	ctx_add(ctx, "General", "RequestState", o);
	o = cJSON_CreateObject();
	cJSON *pi = cJSON_AddObjectToObject(o, "power_info");
	cJSON_AddBoolToObject(pi, "has_battery", 0);
	cJSON_AddBoolToObject(pi, "is_connect_power", 1);
	ctx_add(ctx, "System", "DeviceState", o);
}

static int send_recognize(struct aivs *a, int follow_up)
{
	cJSON *e = event("SpeechRecognizer", "Recognize", a->dialog), *p = cJSON_GetObjectItem(e, "payload");
	cJSON *ctx = cJSON_AddArrayToObject(e, "context"), *o;
	if (a->turn_asr_only) {
		o = cJSON_CreateObject();
		cJSON_AddItemToObject(o, "disabled", cJSON_CreateStringArray((const char *[]){ "NLP", "TTS" }, 2));
		ctx_add(ctx, "Execution", "RequestControl", o);
	}
	o = cJSON_CreateObject();
	static const char *const mode_names[] = { "LIST", "SINGLE", "LIST", "SHUFFLE" };
	int mode = a->cb->playback_mode ? a->cb->playback_mode(a->cb->ctx) : 0;
	if (mode < 0 || mode > 3) mode = 0;
	cJSON_AddStringToObject(o, "play_mode", mode_names[mode]);
	int playback = a->cb->playback_state ? a->cb->playback_state(a->cb->ctx) : 0;
	cJSON_AddStringToObject(o, "status", playback == 1 ? "PLAYING" : playback == 2 ? "PAUSED" : "STOP");
	char item[33] = "";
	uint32_t position = 0;
	if (a->cb->playback_snapshot)
		a->cb->playback_snapshot(a->cb->ctx, item, sizeof item, &position);
	cJSON_AddStringToObject(o, "audio_item_id", item);
	cJSON_AddNumberToObject(o, "offset_ms", position);
	cJSON_AddNumberToObject(o, "volume", a->volume);
	ctx_add(ctx, "AudioPlayer", "PlaybackState", o);
	turn_context(a, ctx, follow_up);
	cJSON *asr = cJSON_AddObjectToObject(p, "asr");
	cJSON_AddStringToObject(asr, "lang", "");
	cJSON_AddBoolToObject(asr, "vad", 1);
	cJSON_AddBoolToObject(p, "enable_natural_record_v2", 1);
	cJSON *tts = cJSON_AddObjectToObject(p, "tts");
	cJSON_AddStringToObject(tts, "lang", "");
	cJSON_AddStringToObject(tts, "speaker", "");
	cJSON_AddStringToObject(tts, "vendor", config_get(a->cfg, "aivs.tts_vendor", "AiNiRobot"));
	cJSON_AddNumberToObject(tts, "volume", a->volume);
	return send_event(a, e);
}

/* the stream-finished events of the current turn */
static int send_empty(struct aivs *a, const char *ns, const char *name)
{
	return send_event(a, event(ns, name, a->dialog));
}

/* ---- audio ---- */

static int flush_packets(struct aivs *a)
{
	if (!a->pkt_len) return 0;
	int r = a->ws ? ws_send(a->ws, WS_BINARY, a->pkt, a->pkt_len) : -1;
	if (r) a->broken = 1;
	a->pkt_len = a->pkt_frames = 0;
	return r;
}

static int encode_frame(struct aivs *a, const int16_t *pcm)
{
	int n = opus_encode(a->enc, pcm, FRAME, a->pkt + a->pkt_len + 2, 1276);
	if (n < 0) return -1;
	a->pkt[a->pkt_len] = n >> 8;
	a->pkt[a->pkt_len + 1] = n;
	a->pkt_len += 2 + n;
	if (++a->pkt_frames == FRAMES_PER_MSG) return flush_packets(a);
	return 0;
}

static int push_audio(struct aivs *a, const int16_t *pcm, size_t n)
{
	while (n) {
		size_t room = (size_t)(FRAME - a->npend), k = room < n ? room : n;
		memcpy(a->pend + a->npend, pcm, k * sizeof *pcm);
		a->npend += k;
		pcm += k;
		n -= k;
		if (a->npend == FRAME) {
			a->npend = 0;
			if (encode_frame(a, a->pend)) return -1;
		}
	}
	return 0;
}

/* end of a stream: zero-pad the last frame (as the SDK does) and send what is left */
static int finish_audio(struct aivs *a)
{
	if (a->npend) {
		memset(a->pend + a->npend, 0, (FRAME - a->npend) * sizeof *a->pend);
		a->npend = 0;
		if (encode_frame(a, a->pend)) return -1;
	}
	return flush_packets(a);
}

static void reset_encoder(struct aivs *a)
{
	opus_encoder_ctl(a->enc, OPUS_RESET_STATE);
	a->npend = a->pkt_len = a->pkt_frames = 0;
}

/* ---- connection ---- */

static void disconnect(struct aivs *a, const char *why)
{
	if (!a->ws) return;
	fprintf(stderr, "aivs: disconnected (%s)\n", why);
	ws_close(a->ws);
	a->ws = NULL;
	a->broken = 0;
	a->next_retry = now_ms() + a->retry_ms;
	if (a->say_active) {
		a->say_active = a->say_speaking = 0;
		a->say_dialog[0] = 0;
		a->cb->audio_end(a->cb->ctx, -1);
	}
	if (a->active) {
		a->active = a->capturing = a->recognizing = 0;
		if (a->speaking) { a->speaking = 0; a->cb->audio_end(a->cb->ctx, -1); }
		a->cb->done(a->cb->ctx, -1);
	}
}

static int auth_header(const struct config *cfg, const struct config *id, const char *app_id, char *out, size_t size)
{
	char token[512], session[256];
	const char *tf = config_get(cfg, "aivs.token_file", "/data/lx06/miio_token");
	const char *sf = config_get(cfg, "aivs.session_file", "/data/lx06/miio_sessionid");
	const char *dev = config_get(id, "device_id", "");
	if (read_line(tf, token, sizeof token) || read_line(sf, session, sizeof session) || !*dev || !*app_id)
		return -1;
	int n = snprintf(out, size, "MIOT-TOKEN-V1 app_id:%s,session_id:%s,token:%s,device_id:%s", app_id, session,
			 token, dev);
	memset(token, 0, sizeof token);
	return n < 0 || (size_t)n >= size ? -1 : 0;
}

int aivs_authorization(void *b, char *out, size_t size)
{
	struct aivs *a = b;
	return auth_header(a->cfg, a->id, a->app_id, out, size);
}

/* the same header without a backend instance (no connection), for plain HTTPS calls */
int aivs_authorization_cfg(const struct config *cfg, char *out, size_t size)
{
	struct config *id = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	int r = auth_header(cfg, id, config_get(id, "app_id", config_get(cfg, "aivs.app_id", "")), out, size);
	config_free(id);
	return r;
}

static int do_connect(struct aivs *a)
{
	char auth[1024], date[64];
	if (!net_clock_set() && !strncmp(a->url, "wss:", 4)) {
		if (!a->clock_warned++) fprintf(stderr, "aivs: waiting for the clock (NTP) before connecting\n");
		a->next_retry = now_ms() + NET_CLOCK_POLL_MS;
		return -1;
	}
	if (aivs_authorization(a, auth, sizeof auth)) {
		fprintf(stderr, "aivs: credentials missing (identity, token or session file)\n");
		a->next_retry = now_ms() + 30000;
		return -1;
	}
	char conn_id[33];
	new_id(conn_id);
	time_t t = time(NULL);
	struct tm g;
	gmtime_r(&t, &g);
	strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", &g);
	struct ws_header h[] = {
		{ "Authorization", auth }, { "Client-Connection-Id", conn_id }, { "Content-Type", "application/json" },
		{ "Date", date }, { "Heartbeat-Client", "90" },
		{ "User-Agent", a->ua }, { NULL, NULL },
	};
	a->ws = ws_connect(a->url, h, a->ca, 5000);
	memset(auth, 0, sizeof auth);
	if (!a->ws) {
		/* 401: the token was revoked (re-pairing, reset) before its renewal time; the files are read again
		 * on every attempt, so ask for a fresh one */
		if (ws_last_status == 401 && a->cb->auth_failed) a->cb->auth_failed(a->cb->ctx);
		a->next_retry = now_ms() + a->retry_ms;
		if (a->retry_ms < 60000) a->retry_ms *= 2;
		return -1;
	}
	a->retry_ms = 2000;
	a->next_ping = now_ms() + PING_MS;
	/* Over plain ws the server opens with Settings.ConnectionChallenge (answered in on_text); over wss it sends
	 * nothing until the client speaks, so announce the client right away. */
	if (send_global_config(a)) {
		disconnect(a, "send");
		return -1;
	}
	fprintf(stderr, "aivs: connected\n");
	if (a->cb->ready) a->cb->ready(a->cb->ctx);
	return 0;
}

/* ---- incoming ---- */

static const char *str(cJSON *o, const char *k)
{
	const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
	return s ? s : "";
}

/* AIVS voiceprint carriers are not documented consistently across services:
 * accept common id field names in results/payload or nested voiceprint objects. */
static const char *speaker_object(const cJSON *o)
{
	if (!cJSON_IsObject(o)) return NULL;
	static const char *keys[] = { "speaker_id", "voiceprint_id", "voice_print_id", "user_id", "speaker" };
	for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
		const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, keys[i]));
		if (s && *s) return s;
	}
	static const char *nested[] = { "voiceprint", "voiceprint_info", "speaker_info", "voiceprint_result" };
	for (size_t i = 0; i < sizeof nested / sizeof *nested; i++) {
		const char *s = speaker_object(cJSON_GetObjectItem(o, nested[i]));
		if (s) return s;
	}
	return NULL;
}

static const char *speaker_payload(const cJSON *p)
{
	const char *s = speaker_object(p);
	if (s) return s;
	static const char *lists[] = { "results", "voiceprints", "voiceprint_results" };
	for (size_t i = 0; i < sizeof lists / sizeof *lists; i++) {
		const cJSON *a = cJSON_GetObjectItem(p, lists[i]);
		if (!cJSON_IsArray(a)) continue;
		for (const cJSON *item = a->child; item; item = item->next) {
			s = speaker_object(item);
			if (s) return s;
		}
	}
	return NULL;
}

static void ack(struct aivs *a, const char *id)
{
	cJSON *e = event("System", "Ack", NULL), *p = cJSON_GetObjectItem(e, "payload");
	cJSON_AddStringToObject(p, "id", id);
	cJSON_AddStringToObject(p, "type", "Instruction");
	send_event(a, e);
}

static void end_capture(struct aivs *a)
{
	if (!a->capturing) return;
	a->capturing = 0;
	if (a->recognizing) {
		finish_audio(a);
		send_empty(a, "SpeechRecognizer", "RecognizeStreamFinished");
	}
}

static void on_text(struct aivs *a, const uint8_t *data, size_t len)
{
	cJSON *j = cJSON_ParseWithLength((const char *)data, len);
	if (!j) {
		fprintf(stderr, "aivs: unparsable text message (%zu bytes)\n", len);
		return;
	}
	cJSON *h = cJSON_GetObjectItem(j, "header"), *p = cJSON_GetObjectItem(j, "payload");
	const char *ns = str(h, "namespace"), *name = str(h, "name");
	if (a->debug && !a->alarm_request) fprintf(stderr, "aivs: <- %.*s\n", (int)(len > 600 ? 600 : len), (const char *)data);
	else {
		const char *did = str(h, "dialog_id");
		int current = (a->active && !strcmp(did, a->dialog)) ||
			      (a->say_active && !strcmp(did, a->say_dialog));
		fprintf(stderr, "aivs: <- %s.%s%s\n", ns, name, current ? "" : " (other turn)");
	}
	if (!strcmp(ns, "Settings") && !strcmp(name, "ConnectionChallenge")) {
		const char *c = str(p, "challenge");
		uint8_t md[16];
		char hex[33];
		EVP_Digest(c, strlen(c), md, NULL, EVP_md5(), NULL);
		for (int i = 0; i < 16; i++) sprintf(hex + 2 * i, "%02x", md[i]);
		cJSON *e = event("Settings", "ConnectionChallengeAck", NULL);
		cJSON_AddStringToObject(cJSON_GetObjectItem(e, "payload"), "challenge_md5", hex);
		send_event(a, e);
	} else if (a->say_active && *str(h, "dialog_id") &&
		   !strcmp(str(h, "dialog_id"), a->say_dialog)) {
		if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "Speak")) {
			a->say_speaking = 1;
		} else if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "FinishSpeakStream")) {
			a->say_active = a->say_speaking = 0;
			a->say_dialog[0] = 0;
			a->cb->audio_end(a->cb->ctx, 0);
		} else if (!strcmp(ns, "Dialog") && !strcmp(name, "Finish")) {
			int spoke = a->say_speaking;
			a->say_active = a->say_speaking = 0;
			a->say_dialog[0] = 0;
			a->cb->audio_end(a->cb->ctx, spoke ? 0 : -1);
		} else if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "SpeakStream")) {
			/* sentence text is not rendered; audio is in binary messages */
		} else {
			char *s = cJSON_PrintUnformatted(p ? p : cJSON_CreateObject());
			a->cb->instruction(a->cb->ctx, ns, name, s ? s : "{}");
			free(s);
		}
	} else if (!a->active || (*str(h, "dialog_id") && strcmp(str(h, "dialog_id"), a->dialog))) {
		/* outside the current turn: late directives of a cancelled or barged-in turn */
	} else if (a->alarm_request && !strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "Speak") && *str(p, "url")) {
		char *s = cJSON_PrintUnformatted(p);
		if (s) a->cb->instruction(a->cb->ctx, ns, name, s);
		free(s);
	} else if (!a->alarm_request && !strcmp(ns, "SpeechRecognizer") && !strcmp(name, "VoiceprintRecognizeResult")) {
		/* Xiaomi cloud: {"result":{"id":..,"nick_name":..}}, sent ~0.1 s after the wake
		 * word; the nickname comes from the Mi Home voiceprint enrollment. An empty id
		 * means no enrolled voice matched . */
		const cJSON *res = cJSON_GetObjectItem(p, "result");
		const cJSON *jid = cJSON_GetObjectItem(res, "id");
		const char *speaker = NULL, *nick = NULL;
		char num[32];
		if (cJSON_IsString(jid)) speaker = jid->valuestring;
		else if (cJSON_IsNumber(jid)) {
			snprintf(num, sizeof num, "%.0f", jid->valuedouble);
			speaker = num;
		}
		if (speaker && *speaker) nick = cJSON_GetStringValue(cJSON_GetObjectItem(res, "nick_name"));
		else speaker = speaker_payload(p);
		if (speaker && *speaker && a->cb->speaker) a->cb->speaker(a->cb->ctx, speaker, nick);
	} else if (!a->alarm_request && !strcmp(ns, "SpeechRecognizer") && !strcmp(name, "RecognizeResult")) {
		cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItem(p, "results"), 0);
		const char *speaker = speaker_payload(p);
		if (!speaker) speaker = speaker_object(r);
		if (speaker && a->cb->speaker) a->cb->speaker(a->cb->ctx, speaker, NULL);
		int fin = cJSON_IsTrue(cJSON_GetObjectItem(p, "is_final"));
		a->cb->text(a->cb->ctx, str(r, "text"), fin ? (a->turn_asr_only ? 1 : 2) : 0);
	} else if (!strcmp(ns, "SpeechRecognizer") && !strcmp(name, "StopCapture")) {
		ack(a, str(h, "id"));
		if (a->capturing) { end_capture(a); a->cb->stop_capture(a->cb->ctx); }
	} else if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "Speak")) {
		/* Agent synthesis is handled separately above. An ASR-only
		 * recognition must never play an unsolicited cloud answer. */
		if (!(a->recognizing && a->turn_asr_only)) a->speaking = 1;
	} else if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "FinishSpeakStream")) {
		if (a->speaking) { a->speaking = 0; a->cb->audio_end(a->cb->ctx, 0); }
	} else if (!strcmp(ns, "SpeechSynthesizer") && !strcmp(name, "SpeakStream")) {
		/* text of the answer, sentence by sentence; the audio is in the binary messages */
	} else if (!strcmp(ns, "Dialog") && !strcmp(name, "Finish") && !strcmp(str(h, "dialog_id"), a->dialog)) {
		end_capture(a);
		if (a->speaking) { a->speaking = 0; a->cb->audio_end(a->cb->ctx, 0); }
		a->active = a->recognizing = 0;
		a->cb->done(a->cb->ctx, 0);
	} else if (strcmp(ns, "System") || strcmp(name, "Heartbeat")) {
		char *s = cJSON_PrintUnformatted(p ? p : cJSON_CreateObject());
		a->cb->instruction(a->cb->ctx, ns, name, s ? s : "{}");
		free(s);
	}
	cJSON_Delete(j);
}

static void on_msg(void *ctx, int type, const uint8_t *data, size_t len)
{
	struct aivs *a = ctx;
	if (type == WS_TEXT) on_text(a, data, len);
	else if (a->say_active && a->say_speaking) a->cb->audio(a->cb->ctx, "mp3", 0, data, len);
	else if (a->active && a->speaking) a->cb->audio(a->cb->ctx, "mp3", 0, data, len);
}

/* ---- backend ops ---- */

static void *aivs_create(const struct config *cfg, const struct backend_cb *cb)
{
	struct aivs *a = calloc(1, sizeof *a);
	if (!a) return NULL;
	a->cb = cb;
	a->cfg = cfg;
	a->id = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	a->url = config_get(cfg, "aivs.url", "wss://speech.ai.xiaomi.com/speech/v1.0/longaccess");
	a->ca = config_get(cfg, "aivs.ca_file", NULL);
	a->ua = config_get(cfg, "aivs.user_agent", "LX06; OS/OpenWrt Channel/Stable Rom/1.94.13 SSE/xiaomi Frontend/1.2.4_0");
	a->debug = config_int(cfg, "aivs.debug", 0);
	a->app_id = config_get(a->id, "app_id", config_get(cfg, "aivs.app_id", ""));
	a->volume = config_int(cfg, "aivs.volume", 60);
	a->bitrate = config_int(cfg, "aivs.opus_bitrate", 32000);
	a->retry_ms = 2000;
	int err;
	a->enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err);
	if (!a->enc) { config_free(a->id); free(a); return NULL; }
	opus_encoder_ctl(a->enc, OPUS_SET_BITRATE(a->bitrate));
	opus_encoder_ctl(a->enc, OPUS_SET_COMPLEXITY(5));
	do_connect(a);	/* keep the connection up between turns, like the stock client */
	return a;
}

static void aivs_destroy(void *b)
{
	struct aivs *a = b;
	if (a->ws) ws_close(a->ws);
	opus_encoder_destroy(a->enc);
	config_free(a->id);
	free(a);
}

static int aivs_begin(void *b, const struct wake_info *wi)
{
	struct aivs *a = b;
	if (!a->ws && do_connect(a)) return -1;
	reset_encoder(a);
	new_id(a->dialog);
	a->active = a->capturing = 1;
	a->speaking = a->recognizing = 0;
	int follow_up = !strcmp(wi->kind, "manual");
	a->wake_left = follow_up ? 0 : wi->wake_samples;
	fprintf(stderr, "aivs: turn (%s, wake word %d samples)\n", wi->kind, a->wake_left);
	if (!follow_up && send_wakeup(a, wi)) return -1;
	if (follow_up) {
		if (send_recognize(a, 1)) return -1;
		a->recognizing = 1;
	}
	return 0;
}

static int aivs_audio(void *b, const int16_t *pcm, size_t n)
{
	struct aivs *a = b;
	if (!a->ws || !a->capturing) return a->ws ? 0 : -1;
	if (a->wake_left > 0) {
		size_t k = (size_t)a->wake_left < n ? (size_t)a->wake_left : n;
		if (push_audio(a, pcm, k)) return -1;
		a->wake_left -= k;
		pcm += k;
		n -= k;
		if (!a->wake_left) {	/* wake word done: close its stream, open the query */
			fprintf(stderr, "aivs: wake word sent, recognizing\n");
			if (finish_audio(a) || send_empty(a, "SpeechWakeup", "WakeupStreamFinished")) return -1;
			reset_encoder(a);
			if (send_recognize(a, 0)) return -1;
			a->recognizing = 1;
		}
	}
	return n ? push_audio(a, pcm, n) : 0;
}

static int aivs_end(void *b, int cancel)
{
	struct aivs *a = b;
	fprintf(stderr, "aivs: end of %s (wake word left %d)\n", cancel ? "turn" : "speech", a->wake_left);
	if (cancel) {	/* forget the turn; its late directives are ignored */
		a->active = a->capturing = a->recognizing = a->speaking = 0;
		return 0;
	}
	if (a->capturing && a->wake_left > 0) {	/* ended inside the wake word: nothing to recognize */
		finish_audio(a);
		send_empty(a, "SpeechWakeup", "WakeupStreamFinished");
		a->capturing = 0;
		a->active = 0;
		a->cb->done(a->cb->ctx, 0);
		return 0;
	}
	end_capture(a);
	return a->broken ? -1 : 0;
}

static int aivs_set_turn_asr_only(void *b, int asr_only)
{
	struct aivs *a = b;
	a->turn_asr_only = !!asr_only;
	return 0;
}

/* A text turn: the cloud understands and executes `text` as if spoken. silent: no speech answer. */
int aivs_query(void *b, const char *text, int silent)
{
	struct aivs *a = b;
	if (!a->ws || !text || !*text || a->capturing || a->active) return -1;
	new_id(a->dialog);
	a->active = 1;
	a->speaking = a->recognizing = a->alarm_request = 0;
	cJSON *e = event("Nlp", "Request", a->dialog), *p = cJSON_GetObjectItem(e, "payload");
	cJSON_AddStringToObject(p, "query", text);
	cJSON *ctx = cJSON_AddArrayToObject(e, "context");
	if (silent) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddItemToObject(o, "disabled", cJSON_CreateStringArray((const char *[]){ "TTS" }, 1));
		ctx_add(ctx, "Execution", "RequestControl", o);
	}
	turn_context(a, ctx, 0);
	fprintf(stderr, "aivs: text turn%s\n", silent ? " (silent)" : "");
	if (send_event(a, e)) {
		a->active = 0;
		return -1;
	}
	return 0;
}

int aivs_alarm_request(void *b, const char *type, const char *text)
{
	struct aivs *a = b;
	if (!a->ws || a->capturing) return -1;
	new_id(a->dialog);
	a->active = a->alarm_request = 1;
	a->speaking = 0;
	cJSON *e = type ? event("General", "FetchResource", a->dialog)
			: event("SpeechSynthesizer", "Synthesize", a->dialog);
	cJSON *p = cJSON_GetObjectItem(e, "payload");
	if (type) {
		cJSON_AddStringToObject(p, "type", type);
		cJSON_AddStringToObject(p, "command", text);
		cJSON_AddBoolToObject(p, "needs_cache", 1);
	} else {
		cJSON_AddStringToObject(p, "text", text);
	}
	return send_event(a, e);
}

static int aivs_say(void *b, const char *text)
{
	struct aivs *a = b;
	if (!a->ws) return 0;
	if (!text || !*text || a->capturing || a->say_active || a->alarm_request) return -1;
	new_id(a->say_dialog);
	a->say_active = 1;
	a->say_speaking = 0;
	cJSON *e = event("SpeechSynthesizer", "Synthesize", a->say_dialog);
	cJSON_AddStringToObject(cJSON_GetObjectItem(e, "payload"), "text", text);
	if (send_event(a, e)) {
		a->say_active = a->say_speaking = 0;
		a->say_dialog[0] = 0;
		return -1;
	}
	return 1;
}

static int aivs_say_available(void *b)
{
	struct aivs *a = b;
	return a->ws != NULL;
}

static void aivs_say_cancel(void *b)
{
	struct aivs *a = b;
	a->say_active = a->say_speaking = 0;
	a->say_dialog[0] = 0;
}

static int aivs_fds(void *b, struct pollfd *p, int max)
{
	struct aivs *a = b;
	if (!a->ws || max < 1) return 0;
	p[0] = (struct pollfd){ .fd = ws_fd(a->ws), .events = POLLIN };
	return 1;
}

static void aivs_handle(void *b, const struct pollfd *p, int n)
{
	struct aivs *a = b;
	for (int i = 0; i < n; i++)
		if (a->ws && p[i].fd == ws_fd(a->ws) && p[i].revents) {
			if (ws_read(a->ws, on_msg, a)) a->broken = 1;
			if (a->broken) disconnect(a, "read");
		}
}

static int aivs_timeout(void *b)
{
	struct aivs *a = b;
	long long t = a->ws ? a->next_ping : a->next_retry;
	long long d = t - now_ms();
	return d < 0 ? 0 : (int)(d > 60000 ? 60000 : d);
}

static void aivs_report_playback(void *b, int status, int mode, const char *item, uint32_t position_ms)
{
	struct aivs *a = b;
	if (!a || !a->ws) return;
	static const char *const mode_names[] = { "LIST", "SINGLE", "LIST", "SHUFFLE" };
	if (mode < 0 || mode > 3) mode = 0;
	cJSON *e = event("AudioPlayer", "PlaybackState", NULL);
	cJSON *p = cJSON_GetObjectItem(e, "payload");
	cJSON_AddStringToObject(p, "status", status == 1 ? "PLAYING" : status == 2 ? "PAUSED" : "STOP");
	cJSON_AddStringToObject(p, "play_mode", mode_names[mode]);
	cJSON_AddStringToObject(p, "audio_item_id", item ? item : "");
	cJSON_AddNumberToObject(p, "offset_ms", position_ms);
	cJSON_AddNumberToObject(p, "volume", a->volume);
	if (send_event(a, e)) a->broken = 1;
}

static void aivs_tick(void *b)
{
	struct aivs *a = b;
	long long t = now_ms();
	if (a->ws && t >= a->next_ping) {
		a->next_ping = t + PING_MS;
		if (ws_ping(a->ws)) disconnect(a, "ping");
	} else if (!a->ws && t >= a->next_retry) {
		do_connect(a);
	}
}

const struct backend_ops backend_aivs = {
	.name = "aivs",
	.create = aivs_create, .destroy = aivs_destroy,
	.begin = aivs_begin, .audio = aivs_audio, .end = aivs_end,
	.set_turn_asr_only = aivs_set_turn_asr_only,
	.say = aivs_say, .say_available = aivs_say_available, .say_cancel = aivs_say_cancel,
	.fds = aivs_fds, .handle = aivs_handle, .timeout_ms = aivs_timeout, .tick = aivs_tick,
	.report_playback = aivs_report_playback,
};
