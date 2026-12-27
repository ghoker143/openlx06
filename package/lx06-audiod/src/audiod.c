/* lx06-audiod: microphone daemon, the counterpart of the stock mipns-xiaomi / xaudio pipeline.
 *
 *   capture hw:0,1 (48 kHz, 8 x S32: mics 0-5, 6-7 = amplifier SDOUT reference)
 *   -> recorder: DC notch, 48k -> 16k, 16-bit, x4 (stock: << 2)
 *   -> afe (afe.h): AEC, DOA, beam; wake + asr streams
 *   -> wake stream -> Rice wake-word engine (rice.h)
 *   -> asr stream  -> stock DNN VAD (dnnvad.h; falls back to the afe energy VAD without vad.bin)
 *
 * Sockets (in the -s directory, default /run/lx06-audiod):
 *   event  text, one line per event to every connected client:
 *            wakeup angle=<deg> score=<s> start=<frame> end=<frame> power=<p>
 *            suspect angle=<deg> score=<s> ...        (L1 hit that L2 rejected: not a wake-up, for the log only.
 *                                                       Stock merely uploads some as training samples)
 *            vad begin | vad end | vad timeout         (the utterance after a wake-up)
 *            heard power=<p>                           (only while an arbiter is on, see below)
 *            yield                                     (the wake word was for another speaker)
 *          clients may write commands: "wakeup" (start an utterance as if woken), "cancel".
 *          Arbiter: after "arbiter on" from a client (lx06-nearest), a wake word is announced as "heard" and only
 *          becomes a wakeup when that client answers "win" or ARBITER_MS pass; "lose" drops it. The audio is
 *          buffered meanwhile, nothing said is lost.
 *          power = afe_voice_power(): how close the talker is, comparable between speakers.
 *   asr    16 kHz mono s16le: a connection blocks until the next wake-up, then receives the asr stream
 *          from the start of the wake word until the end of the utterance, and is closed. A wake word during an
 *          utterance closes it too and starts a new one: connect again at once to get that.
 *
 * With live capture, wakeup and suspect lines also go to syslog.
 *
 * Hook: every event line is also passed to an executable (-x, default /etc/lx06-audiod/event-hook if present)
 * as arguments, e.g. `event-hook wakeup angle=60 score=0.2 start=12 end=95` or `event-hook vad end`, for LEDs,
 * prompt tones and the like. It runs asynchronously; the daemon does not wait for it.
 *
 * Testing: -i file|- reads a raw hw:0,1 capture instead of ALSA (realtime pacing off); -d dir dumps the
 * 16 kHz input (7 ch planar blocks, see tools/afe) and the wake/asr streams.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "afe.h"
#include "dnnvad.h"
#include "dsp.h"
#include "rice.h"
#include "mic_params.h"

#define DEFAULT_HOOK "/etc/lx06-audiod/event-hook"
#define DEFAULT_VAD "/usr/share/lx06/dnnvad/vad.bin"
#define CH 8
#define REF_CH 6
#define DEC 3
#define TAPS 96
#define IN_FRAMES (AFE_BLOCK * DEC)	/* 384 frames at 48 kHz per 8 ms block */
#define RING_SECS 4
#define RING (RING_SECS * AFE_RATE)
#define MAX_CLIENTS 8
#define F2B(f) ((f) * 5 / 4)		/* 10 ms frames -> 8 ms blocks */

/* Utterance end-pointing, in 10 ms frames. Stock uses 10/50/600/500 (vad_config.json, xaudio_engine.conf) but
 * leaves the real decision to the cloud (StopCapture); on its own a 0.5 s pause cut people off right after the
 * wake word, so the local defaults are more patient. -e/-w/-t override end silence, wait for speech, maximum. */
#define VAD_MIN_VOICE 20	/* speech must last 0.2 s to count as begun */
#define JOIN_BLOCKS 25		/* a new utterance waits up to 0.2 s for a client that is just reconnecting */
#define ARBITER_MS 600		/* longest wait for the arbiter; it has its own, shorter limit */
#define VAD_GRACE 30		/* ignore the first 0.3 s after a wake word: its tail and the room's reverb */
static int vad_min_sil = 100, vad_no_begin = 800, vad_timeout = 1500;

static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

struct recorder {
	float fir[TAPS];
	v4f hist[TAPS - 1 + IN_FRAMES][CH / 4];	/* the last inputs, all channels side by side as captured */
	v4f dc_x[CH / 4], dc_y[CH / 4];
	float gain;
};

static void rec_init(struct recorder *r, float gain)
{
	double fc = 7200.0 / 48000.0, sum = 0;
	memset(r, 0, sizeof *r);
	for (int i = 0; i < TAPS; i++) {
		double n = i - (TAPS - 1) / 2.0;
		double s = n == 0 ? 2 * fc : sin(2 * M_PI * fc * n) / (M_PI * n);
		double w = 0.42 - 0.5 * cos(2 * M_PI * i / (TAPS - 1)) + 0.08 * cos(4 * M_PI * i / (TAPS - 1));
		r->fir[i] = (float)(s * w);
		sum += r->fir[i];
	}
	for (int i = 0; i < TAPS; i++) r->fir[i] /= (float)sum;
	r->gain = gain;
}

static int16_t clip16(float v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v); }

/* 384 interleaved 48k frames -> 128 samples per channel (mics, then the reference). The eight channels are two
 * vectors; the filter is summed in parts because of the latency of the multiplier (dsp.h). */
static void rec_run(struct recorder *r, const int32_t *in, int16_t out[AFE_MICS + 1][AFE_BLOCK])
{
	memmove(r->hist, r->hist + IN_FRAMES, (TAPS - 1) * sizeof *r->hist);
	for (int v = 0; v < 2; v++) {
		v4f x0 = r->dc_x[v], y = r->dc_y[v];
		for (int i = 0; i < IN_FRAMES; i++, in += CH) {
			v4f x = v4_from_int(in) * (1.0f / 65536);
			r->hist[TAPS - 1 + i][v] = y = x - x0 + 0.995f * y;
			x0 = x;
		}
		in += 4 - IN_FRAMES * CH;
		r->dc_x[v] = x0;
		r->dc_y[v] = y;
	}
	for (int i = 0; i < AFE_BLOCK; i++) {
		const v4f (*w)[2] = (const v4f (*)[2])&r->hist[i * DEC + DEC - 1];
		v4f a0 = { 0 }, a1 = a0, b0 = a0, b1 = a0;
		for (int k = 0; k < TAPS; k += 4, w += 4) {
			v4f c = v4_load(r->fir + k);
			a0 += w[0][0] * c[0];
			a1 += w[0][1] * c[0];
			b0 += w[1][0] * c[1];
			b1 += w[1][1] * c[1];
			a0 += w[2][0] * c[2];
			a1 += w[2][1] * c[2];
			b0 += w[3][0] * c[3];
			b1 += w[3][1] * c[3];
		}
		a0 += b0;
		a1 += b1;
		for (int c = 0; c <= AFE_MICS; c++) out[c][i] = clip16((c < 4 ? a0[c] : a1[c - 4]) * r->gain);
	}
}

/* ---- sockets ---- */

struct client { int fd; char buf[128]; int len; };

struct server {
	int ev_listen, asr_listen;
	struct client ev[MAX_CLIENTS];
	int asr_wait[MAX_CLIENTS];	/* waiting for the next utterance */
	int asr_live[MAX_CLIENTS];	/* receiving the current utterance */
	int arbiter;			/* index in ev, or -1 */
};

static int listen_unix(const char *dir, const char *name)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s/%s", dir, name);
	unlink(sa.sun_path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 4)) {
		perror(sa.sun_path);
		return -1;
	}
	return fd;
}

static void add_fd(int *set, int fd)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (set[i] < 0) { set[i] = fd; return; }
	close(fd);
}

static const char *hook;

static void run_hook(const char *line)
{
	char buf[256], *argv[16], *tok, *p = buf;
	int argc = 1;
	if (!hook) return;
	snprintf(buf, sizeof buf, "%s", line);
	argv[0] = (char *)hook;
	while (argc < 15 && (tok = strsep(&p, " \n"))) if (*tok) argv[argc++] = tok;
	argv[argc] = NULL;
	pid_t pid = fork();
	if (pid == 0) {
		execv(hook, argv);
		_exit(127);
	}
}

static void broadcast(struct server *s, const char *line)
{
	size_t n = strlen(line);
	fputs(line, stdout);
	run_hook(line);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (s->ev[i].fd >= 0 && write(s->ev[i].fd, line, n) != (ssize_t)n) {
			close(s->ev[i].fd);
			s->ev[i].fd = -1;
		}
}

static void send_asr(struct server *s, const int16_t *pcm, int n)
{
	for (int i = 0; i < MAX_CLIENTS; i++) {
		int fd = s->asr_live[i];
		if (fd < 0) continue;
		/* non-blocking: a client that falls more than the socket buffer behind is dropped */
		if (write(fd, pcm, n * sizeof *pcm) != (ssize_t)(n * sizeof *pcm)) {
			close(fd);
			s->asr_live[i] = -1;
		}
	}
}

static void end_asr(struct server *s)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (s->asr_live[i] >= 0) { close(s->asr_live[i]); s->asr_live[i] = -1; }
}

/* Accept new clients and read commands; returns a command bit set. */
enum { CMD_WAKEUP = 1, CMD_CANCEL = 2, CMD_WIN = 4, CMD_LOSE = 8 };

static int poll_server(struct server *s)
{
	int fd, cmd = 0;
	while (s->ev_listen >= 0 && (fd = accept4(s->ev_listen, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int i;
		for (i = 0; i < MAX_CLIENTS && s->ev[i].fd >= 0; i++);
		if (i == MAX_CLIENTS) { close(fd); continue; }
		s->ev[i] = (struct client){ .fd = fd };
	}
	while (s->asr_listen >= 0 && (fd = accept4(s->asr_listen, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int sz = 4 * RING * 2;
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
		add_fd(s->asr_wait, fd);
	}
	if (s->arbiter >= 0 && s->ev[s->arbiter].fd < 0) s->arbiter = -1;	/* gone: dropped by broadcast() */
	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &s->ev[i];
		if (c->fd < 0) continue;
		ssize_t n = read(c->fd, c->buf + c->len, sizeof c->buf - 1 - c->len);
		if (n == 0 || (n < 0 && errno != EAGAIN)) {
			close(c->fd);
			c->fd = -1;
			if (s->arbiter == i) s->arbiter = -1;
			continue;
		}
		if (n < 0) continue;
		c->len += n;
		char *nl;
		c->buf[c->len] = 0;
		while ((nl = strchr(c->buf, '\n'))) {
			*nl = 0;
			if (!strcmp(c->buf, "wakeup")) cmd |= CMD_WAKEUP;
			else if (!strcmp(c->buf, "cancel")) cmd |= CMD_CANCEL;
			else if (!strcmp(c->buf, "arbiter on")) s->arbiter = i;
			else if (s->arbiter == i && !strcmp(c->buf, "arbiter off")) s->arbiter = -1;
			else if (s->arbiter == i && !strcmp(c->buf, "win")) cmd |= CMD_WIN;
			else if (s->arbiter == i && !strcmp(c->buf, "lose")) cmd |= CMD_LOSE;
			c->len -= nl + 1 - c->buf;
			memmove(c->buf, nl + 1, c->len + 1);
		}
		if (c->len == sizeof c->buf - 1) c->len = 0;
	}
	return cmd;
}

/* ---- lx06-miot local bus: real microphone mute owner ---- */

static struct {
	int fd;
	long long next_ms, next_status_ms;
	char did[64];
	int query_id;
} MB = { .fd = -1 };

static int mic_muted, mic_changed;

static long long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void bus_send(cJSON *m)
{
	if (MB.fd < 0) { cJSON_Delete(m); return; }
	char *s = cJSON_PrintUnformatted(m);
	if (s && send(MB.fd, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
		close(MB.fd);
		MB.fd = -1;
		MB.next_ms = mono_ms() + 2000;
	}
	free(s);
	cJSON_Delete(m);
}

static void bus_notify_mic(int muted)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "local.micmute");
	cJSON_AddBoolToObject(cJSON_AddObjectToObject(m, "params"), "mute", muted);
	bus_send(m);
}

static void apply_mute(struct server *s, struct afe *afe, int *utt, int muted, int notify)
{
	if (mic_muted == muted) return;
	mic_muted = muted;
	mic_changed = 1;
	if (muted) {
		if (*utt) broadcast(s, "vad cancel\n");
		end_asr(s);
		afe_hold(afe, 0);
		*utt = 0;
	}
	if (notify) bus_notify_mic(muted);
}

static cJSON *mic_item_result(const cJSON *req, int code, cJSON *value)
{
	cJSON *r = cJSON_CreateObject();
	const cJSON *did = cJSON_GetObjectItem(req, "did");
	cJSON_AddItemToObject(r, "did", did ? cJSON_Duplicate(did, 1) : cJSON_CreateString(""));
	cJSON_AddNumberToObject(r, "siid", cJSON_GetNumberValue(cJSON_GetObjectItem(req, "siid")));
	cJSON_AddNumberToObject(r, "piid", cJSON_GetNumberValue(cJSON_GetObjectItem(req, "piid")));
	cJSON_AddNumberToObject(r, "code", code);
	if (value) cJSON_AddItemToObject(r, "value", value);
	return r;
}

static void bus_reply(const cJSON *id, cJSON *result)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
	cJSON_AddItemToObject(m, "result", result);
	bus_send(m);
}

static void bus_reply_error(const cJSON *id, int code, const char *msg)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
	cJSON *e = cJSON_AddObjectToObject(m, "error");
	cJSON_AddNumberToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", msg);
	bus_send(m);
}

static void bus_request(cJSON *m, struct server *s, struct afe *afe, int *utt)
{
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *id = cJSON_GetObjectItem(m, "id"), *p = cJSON_GetObjectItem(m, "params");
	if (!method) {
		if (!cJSON_IsNumber(id)) return;
		if (id->valueint == -2) {
			const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "did"));
			if (did) snprintf(MB.did, sizeof MB.did, "%s", did);
		} else if (id->valueint == -3) {
			const cJSON *v = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "value");
			int b;
			if (!json_bool(v, &b) && b) apply_mute(s, afe, utt, 1, 0);
		}
		return;
	}
	if (!id) {	/* notification from miot (physical mute button) */
		if (!strcmp(method, "local.mic_toggle")) apply_mute(s, afe, utt, !mic_muted, 1);
		return;
	}
	if (!strcmp(method, "get_properties") || !strcmp(method, "set_properties")) {
		int set = method[0] == 's';
		cJSON *res = cJSON_CreateArray(), *x;
		cJSON_ArrayForEach(x, p) {
			int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid"));
			int piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid"));
			if (siid != 4 || piid != 1) {
				cJSON_AddItemToArray(res, mic_item_result(x, -4003, NULL));
				continue;
			}
			if (!set) {
				cJSON_AddItemToArray(res, mic_item_result(x, 0, cJSON_CreateBool(mic_muted)));
			} else {
				int b;
				if (json_bool(cJSON_GetObjectItem(x, "value"), &b)) {
					cJSON_AddItemToArray(res, mic_item_result(x, -4005, NULL));
				} else {
					apply_mute(s, afe, utt, b, 1);
					cJSON_AddItemToArray(res, mic_item_result(x, 0, NULL));
				}
			}
		}
		bus_reply(id, res);
	} else if (!strcmp(method, "set_microphone_MicrophoneMute")) {
		int b;
		if (param_bool(p, &b)) bus_reply_error(id, -5001, "invalid parameter");
		else {
			apply_mute(s, afe, utt, b, 1);
			cJSON *ok = cJSON_CreateArray();
			cJSON_AddItemToArray(ok, cJSON_CreateString("ok"));
			bus_reply(id, ok);
		}
	} else if (!strcmp(method, "action")) {
		int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "siid"));
		int aiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "aiid"));
		int b;
		if (siid != 4 || aiid != 1) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddNumberToObject(r, "code", -4003);
			cJSON_AddArrayToObject(r, "out");
			bus_reply(id, r);
			return;
		}
		if (action_bool(p, &b)) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddNumberToObject(r, "code", -4006);
			cJSON_AddArrayToObject(r, "out");
			bus_reply(id, r);
			return;
		}
		apply_mute(s, afe, utt, b, 1);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddNumberToObject(r, "code", 0);
		cJSON_AddArrayToObject(r, "out");
		bus_reply(id, r);
	} else {
		bus_reply_error(id, -32601, "method not supported");
	}
}

static void bus_connect(void)
{
	const char *path = getenv("LX06_MIOT_SOCK");
	if (!path || !*path) path = "/run/lx06/miot.sock";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	MB.next_ms = mono_ms() + 2000;
	if (strlen(path) >= sizeof a.sun_path) return;
	strcpy(a.sun_path, path);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) {
		if (fd >= 0) close(fd);
		return;
	}
	MB.fd = fd;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -1);
	cJSON_AddStringToObject(m, "method", "local.register");
	cJSON *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(p, "name", "audiod");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "methods"), cJSON_CreateString("set_microphone_MicrophoneMute"));
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "siids"), cJSON_CreateNumber(4));
	bus_send(m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -2);
	cJSON_AddStringToObject(m, "method", "local.status");
	bus_send(m);
	m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", -3);
	cJSON_AddStringToObject(m, "method", "local.device_get");
	p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(p, "siid", 4);
	cJSON_AddNumberToObject(p, "piid", 1);
	bus_send(m);
	MB.next_status_ms = mono_ms() + 30000;
}

static void bus_poll(struct server *s, struct afe *afe, int *utt)
{
	long long now = mono_ms();
	if (MB.fd < 0) {
		if (now >= MB.next_ms) bus_connect();
		return;
	}
	char buf[16384];
	ssize_t n;
	while ((n = recv(MB.fd, buf, sizeof buf - 1, MSG_DONTWAIT)) > 0) {
		buf[n] = 0;
		cJSON *m = cJSON_Parse(buf);
		if (m) bus_request(m, s, afe, utt);
		cJSON_Delete(m);
	}
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
		close(MB.fd);
		MB.fd = -1;
		MB.next_ms = now + 2000;
	}
}

/* ---- capture ---- */

static snd_pcm_t *open_capture(const char *dev)
{
	snd_pcm_t *pcm;
	snd_pcm_hw_params_t *hw;
	int err;
	if ((err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, 0)) < 0) {
		fprintf(stderr, "%s: %s\n", dev, snd_strerror(err));
		return NULL;
	}
	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_hw_params_any(pcm, hw);
	snd_pcm_uframes_t period = IN_FRAMES, buffer = IN_FRAMES * 16;
	if ((err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S32_LE)) < 0 ||
	    (err = snd_pcm_hw_params_set_channels(pcm, hw, CH)) < 0 ||
	    (err = snd_pcm_hw_params_set_rate(pcm, hw, 48000, 0)) < 0 ||
	    (err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0 ||
	    (err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer)) < 0 ||
	    (err = snd_pcm_hw_params(pcm, hw)) < 0) {
		fprintf(stderr, "%s: hw params: %s\n", dev, snd_strerror(err));
		snd_pcm_close(pcm);
		return NULL;
	}
	return pcm;
}

static int read_block(snd_pcm_t *pcm, FILE *in, int32_t *buf)
{
	if (in) return fread(buf, sizeof(int32_t) * CH, IN_FRAMES, in) == IN_FRAMES ? 0 : -1;
	snd_pcm_uframes_t got = 0;
	while (got < IN_FRAMES) {
		snd_pcm_sframes_t n = snd_pcm_readi(pcm, buf + got * CH, IN_FRAMES - got);
		if (n == -EPIPE || n == -ESTRPIPE || n == -EINTR) {
			if (quit) return -1;
			fprintf(stderr, "capture: %s, recovering\n", snd_strerror((int)n));
			if (snd_pcm_recover(pcm, (int)n, 1) < 0) return -1;
			continue;
		}
		if (n < 0) { fprintf(stderr, "capture: %s\n", snd_strerror((int)n)); return -1; }
		got += n;
	}
	return 0;
}

/* ---- main ---- */

static FILE *dump_open(const char *dir, const char *name)
{
	char p[512];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	FILE *f = fopen(p, "wb");
	if (!f) perror(p);
	return f;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [-D device] [-i capture.raw|-] [-m model_dir] [-V vad.bin] [-s socket_dir] [-d dump_dir] [-x hook]\n"
		"          [-g input_gain] [-a fixed_angle] [-n (no AEC)] [-v]\n"
		"          [-e end_silence_ms (1000)] [-w wait_for_speech_ms (8000)] [-t max_utterance_ms (15000)]\n",
		argv0);
}

int main(int argc, char **argv)
{
	const char *dev = "hw:0,1", *input = NULL, *models = "/usr/share/lx06/wakeup";
	const char *sockdir = "/run/lx06-audiod", *dumpdir = NULL, *vadpath = DEFAULT_VAD;
	struct afe_config cfg;
	float in_gain = 4;
	int verbose = 0, opt;

	afe_default_config(&cfg);
	if (access(DEFAULT_HOOK, X_OK) == 0) hook = DEFAULT_HOOK;
	while ((opt = getopt(argc, argv, "D:i:m:V:s:d:g:a:x:e:w:t:nvh")) != -1) {
		switch (opt) {
		case 'D': dev = optarg; break;
		case 'i': input = optarg; break;
		case 'm': models = optarg; break;
		case 'V': vadpath = optarg; break;
		case 's': sockdir = optarg; break;
		case 'd': dumpdir = optarg; break;
		case 'x': hook = *optarg ? optarg : NULL; break;
		case 'g': in_gain = strtof(optarg, NULL); break;
		case 'a': cfg.fixed_angle = atoi(optarg); break;
		case 'n': cfg.aec = 0; break;
		case 'v': verbose++; break;
		case 'e': vad_min_sil = atoi(optarg) / 10; break;
		case 'w': vad_no_begin = atoi(optarg) / 10; break;
		case 't': vad_timeout = atoi(optarg) / 10; break;
		default: usage(argv[0]); return 2;
		}
	}

	char l1[512], l2[512];
	snprintf(l1, sizeof l1, "%s/kws-l1.bin", models);
	snprintf(l2, sizeof l2, "%s/kws-l2.bin", models);
	struct rice *rice = rice_new(l1, l2);
	if (!rice) return 1;
	struct afe *afe = afe_new(&cfg);
	if (!afe) { fprintf(stderr, "afe init failed\n"); return 1; }
	struct dnnvad *dvad = NULL;
	if (access(vadpath, R_OK) == 0 && !(dvad = dnnvad_new(vadpath))) return 1;

	snd_pcm_t *pcm = NULL;
	FILE *in = NULL;
	if (input) {
		in = strcmp(input, "-") ? fopen(input, "rb") : stdin;
		if (!in) { perror(input); return 1; }
	} else if (!(pcm = open_capture(dev))) {
		return 1;
	}

	struct server srv = { .ev_listen = -1, .asr_listen = -1, .arbiter = -1 };
	for (int i = 0; i < MAX_CLIENTS; i++) srv.ev[i].fd = srv.asr_wait[i] = srv.asr_live[i] = -1;
	if (strcmp(sockdir, "none")) {
		mkdir(sockdir, 0755);
		srv.ev_listen = listen_unix(sockdir, "event");
		srv.asr_listen = listen_unix(sockdir, "asr");
		if (srv.ev_listen < 0 || srv.asr_listen < 0) return 1;
		/* lx06-nearest talks to other devices and runs without root */
		struct group *gr = getgrnam("lx-agent");
		char p[512];
		snprintf(p, sizeof p, "%s/event", sockdir);
		if (gr && (chown(p, -1, gr->gr_gid) || chmod(p, 0660))) perror(p);
	}

	FILE *d_in = NULL, *d_wake = NULL, *d_asr = NULL;
	if (dumpdir) {
		d_in = dump_open(dumpdir, "in.blk7");
		d_wake = dump_open(dumpdir, "wake.s16");
		d_asr = dump_open(dumpdir, "asr.s16");
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);	/* hooks are reaped automatically */
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (pcm) openlog("lx06-audiod", LOG_PID, LOG_DAEMON);
	fprintf(stderr, "lx06-audiod: %s, models %s / %s, %s vad\n", input ? input : dev, rice_version(rice, 0),
		rice_version(rice, 1), dvad ? "dnn" : "energy");

	static int32_t raw[IN_FRAMES * CH];
	static int16_t ring[RING];		/* asr stream history, for the wake-word pre-roll */
	struct recorder rec;
	int16_t blk[AFE_MICS + 1][AFE_BLOCK], wake[AFE_BLOCK], asr[AFE_BLOCK];
	int16_t frame[RICE_FRAME_SAMPLES];
	int fill = 0;
	long long nblk = 0, ring_pos = 0;	/* ring_pos: total asr samples produced */
	/* utterance state: after a wake-up, until end-pointing */
	int utt = 0, utt_join = 0, utt_voice = 0, utt_sil = 0, utt_frames = 0, utt_begun = 0;	/* counts in blocks */
	long long utt_sent = 0;			/* next asr sample index to send */
	/* a wake word waiting for the arbiter: blocks left, its event line and its first sample */
	int held = 0;
	char held_line[256], line[256];
	long long held_start = 0;

	rec_init(&rec, in_gain);
	while (!quit && read_block(pcm, in, raw) == 0) {
		struct afe_result res;
		struct rice_event ev;
		int cmd = poll_server(&srv);
		bus_poll(&srv, afe, &utt);
		if (mic_changed) {
			char ml[16];
			mic_changed = 0;
			snprintf(ml, sizeof ml, "mute %d\n", mic_muted);
			broadcast(&srv, ml);	/* event clients and the hook (LED ring) */
			/* Wake offsets and ASR pre-roll must share the same sample origin. */
			rice_reset(rice);
			fill = 0;
			memset(ring, 0, sizeof ring);
			ring_pos = 0;
			utt_sent = 0;
			held = 0;
		}
		if (mic_muted)
			for (int fi = 0; fi < IN_FRAMES; fi++)
				for (int c = 0; c < AFE_MICS; c++) raw[fi * CH + c] = 0;

		rec_run(&rec, raw, blk);
		afe_process(afe, (const int16_t (*)[AFE_BLOCK])blk, cfg.aec ? blk[AFE_MICS] : NULL, wake, asr, &res);
		if (d_in) fwrite(blk, sizeof blk, 1, d_in);
		if (d_wake) fwrite(wake, sizeof wake, 1, d_wake);
		if (d_asr) fwrite(asr, sizeof asr, 1, d_asr);
		if (dvad) dnnvad_process(dvad, asr, AFE_BLOCK, &res.vad, NULL);
		for (int n = 0; n < AFE_BLOCK; n++) ring[(ring_pos + n) % RING] = asr[n];
		ring_pos += AFE_BLOCK;
		nblk++;

		/* 128-sample blocks -> 160-sample wake-word frames */
		for (int n = 0; n < AFE_BLOCK; n++) {
			frame[fill++] = wake[n];
			if (fill < RICE_FRAME_SAMPLES) continue;
			fill = 0;
			if (!rice_process(rice, frame, &ev) || mic_muted) continue;
			float power = afe_voice_power(afe);
			snprintf(line, sizeof line, "%s angle=%.0f score=%.4f start=%lld end=%lld power=%.3f\n",
				 ev.type == RICE_WAKEUP ? "wakeup" : "suspect", res.angle, ev.score,
				 (long long)ev.start_frame, (long long)ev.end_frame, power);
			if (pcm) syslog(LOG_INFO, "%.*s%s", (int)strcspn(line, "\n"), line, res.echo ? " playing" : "");
			if (ev.type != RICE_WAKEUP) {
				broadcast(&srv, line);
				continue;
			}
			/* stream from the start of the wake word: the asr and wake streams are sample
			 * aligned, and the engine counts 10 ms frames from the start of the stream */
			held_start = ev.start_frame * RICE_FRAME_SAMPLES;
			strcpy(held_line, line);
			held = srv.arbiter >= 0 ? ARBITER_MS / 8 : 1;
			if (srv.arbiter >= 0) {
				cmd &= ~(CMD_WIN | CMD_LOSE);	/* late answers to an earlier question */
				snprintf(line, sizeof line, "heard power=%.4f\n", power);
				broadcast(&srv, line);
				afe_hold(afe, 1);	/* the talker may go on at once */
			}
		}
		if (held && (cmd & CMD_LOSE)) {
			held = 0;
			broadcast(&srv, "yield\n");
			if (pcm) syslog(LOG_INFO, "yield to another speaker");
			/* whoever was talking to us now talks to the other one */
			if (utt) cmd |= CMD_CANCEL;
			else afe_hold(afe, 0);
		} else if (held && (--held == 0 || (cmd & CMD_WIN) || srv.arbiter < 0)) {
			held = 0;
			broadcast(&srv, held_line);
			if (utt) end_asr(&srv);		/* said again: what came before is void */
			if (held_start < ring_pos - RING) held_start = ring_pos - RING;
			utt = 1;
			utt_sent = held_start;
		}
		if ((cmd & CMD_WAKEUP) && !utt && !mic_muted) {
			held = 0;
			broadcast(&srv, "wakeup angle=-1 score=0 start=0 end=0\n");
			utt = 1;
			utt_sent = ring_pos - AFE_BLOCK;
		}
		if (utt == 1) {	/* utterance start: hold the beam, hand waiting asr clients over */
			utt = 2;
			utt_voice = utt_sil = utt_frames = utt_begun = 0;
			utt_join = JOIN_BLOCKS;
			afe_hold(afe, 1);
		}
		if (utt == 2) {
			if (utt_join) {
				int joined = 0;
				for (int i = 0; i < MAX_CLIENTS; i++)
					if (srv.asr_wait[i] >= 0) {
						add_fd(srv.asr_live, srv.asr_wait[i]);
						srv.asr_wait[i] = -1;
						joined = 1;
					}
				utt_join = joined ? 0 : utt_join - 1;
			}
			while (!utt_join && utt_sent < ring_pos) {
				int off = (int)(utt_sent % RING), n = (int)(ring_pos - utt_sent);
				if (n > RING - off) n = RING - off;
				send_asr(&srv, ring + off, n);
				utt_sent += n;
			}
			/* end-pointing on the afe vad, in 10 ms units */
			utt_frames++;
			int vad = res.vad && utt_frames > F2B(VAD_GRACE);
			if (vad) { utt_voice++; utt_sil = 0; } else { utt_sil++; if (!utt_begun) utt_voice = 0; }
			const char *end = NULL;
			if (!utt_begun && utt_voice >= F2B(VAD_MIN_VOICE)) {
				utt_begun = 1;
				broadcast(&srv, "vad begin\n");
			}
			if (cmd & CMD_CANCEL) end = "vad cancel\n";
			else if (utt_begun && utt_sil >= F2B(vad_min_sil)) end = "vad end\n";
			else if (utt_frames >= F2B(vad_timeout)) end = "vad timeout\n";
			else if (!utt_begun && utt_frames >= F2B(vad_no_begin)) end = "vad timeout\n";
			if (end) {
				broadcast(&srv, end);
				end_asr(&srv);
				afe_hold(afe, 0);
				utt = 0;
			}
		}
		if (verbose && nblk % 125 == 0)
			fprintf(stderr, "t=%.1fs angle=%.0f doa=%.0f vad=%d echo=%d\n", nblk * 0.008, res.angle, res.doa,
				res.vad, res.echo);
	}

	if (pcm) snd_pcm_close(pcm);
	if (srv.ev_listen >= 0) {
		char p[512];
		snprintf(p, sizeof p, "%s/event", sockdir); unlink(p);
		snprintf(p, sizeof p, "%s/asr", sockdir); unlink(p);
	}
	afe_free(afe);
	dnnvad_free(dvad);
	rice_free(rice);
	return 0;
}
