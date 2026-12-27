/*
 * lx06-sound: the only owner of the speaker PCM; mixes client streams by priority.
 *
 *   lx06-sound [-d plughw:0,0] [-s /run/lx06/sound.sock] [-g duck_db] [-v]
 *
 * Why a server: the TAS5805M driver reloads its DSP over I2C (~0.3 s, muted) every time a playback stream
 * starts, so the PCM must stay open and running (fed with silence when idle), and only one process can hold
 * it. Everything that makes sound (answers and prompts, alarms, aux-in, Bluetooth, media) is a client here.
 *
 * Protocol: SOCK_SEQPACKET at /run/lx06/sound.sock, one source per connection, first byte = packet type.
 *   client -> server
 *     'H' {"class":"voice|alarm|aux|media","name":"...","live":false} (alarm: optional volume 0..100)
 *                                                             first packet (class defaults to media);
 *                                                             live = a real-time source on a foreign clock
 *                                                             (Bluetooth, aux-in): see below
 *     'V' u8 master percent (from lx06-miot, 0 = mute)
 *     'F' u32 rate, u8 channels                               format of the following PCM (default 48000/2)
 *     'P' s16le interleaved PCM, at most 100 ms per packet    queued; the server stops reading the socket
 *                                                             while its buffer is full (backpressure)
 *     'E' [u32 id]                                            end of stream: reply 'D' id once played out
 *     'S' [u32 id]                                            drop everything queued now (and a pending
 *                                                             'E'): reply 'D' id
 *     'Z' / 'R'                                               pause / resume (queued audio is kept)
 *     'A' u8                                                  attention: 1 = count as sounding without any audio
 *                                                             (somebody is being listened to), 0 = over
 *   server -> client
 *     'X'                                                     media: another one took over, you are not heard any
 *                                                             more; pause. 'R' takes over again
 *     'D' u32 id                                              finished; id echoes the 'E'/'S' (0 if none)
 *
 * Priority: voice > alarm > what is listened to (aux, media). While a higher one sounds, lower ones are ducked
 * (-g, default -18 dB; ramped over ~30 ms). Among aux and media the one that began last is in front:
 *   - media against media: the other is silenced and told so ('X'). It does not come back by itself.
 *   - aux against media, either way: the other is only ducked. Aux cannot be paused, it is mixed.
 * To begin is to be audible after 2 s of silence, or to resume. A live media source (a phone: its notifications
 * sound like music) takes over from another one only once it has been audible for 1.5 s, and is ducked until then.
 * The loudest requested volume goes
 * on the amplifier; quieter sources are attenuated here. The AEC reference is the amplifier output, so mixing here
 * needs nothing from lx06-audiod.
 *
 * Live sources run on their own clock (the phone's, the ADC's), which drifts against the DAC: such a source is
 * pre-buffered to LIVE_TARGET (40 ms) before it plays, and its resampling ratio is trimmed by a slow PI loop on
 * its buffer level (at most +-2000 ppm, inaudible) so the buffer neither runs dry nor overflows. An underrun
 * (the source stalled) pre-buffers again.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <speex/speex_resampler.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../../lx06-assistant/src/volume.h"

#define RATE 48000
#define CH 2
#define PERIOD 480			/* 10 ms mixed per step */
#define LATENCY_US 120000		/* ALSA buffer */
#define RING (RATE / 2)			/* per-source buffer: 500 ms at 48 kHz stereo */
#define MAXPKT 65536
#define MAXCLI 16
#define HOLD (RATE / 5)			/* a source counts as sounding until 200 ms after its last sample */
#define SILENCE (RATE * 2)		/* not audible for this long: what comes next is a new beginning */
#define SERIOUS (RATE * 3 / 2)		/* a phone's notification is shorter */
#define QUIET 100			/* peak; the aux input is never quite 0 */
#define RAMP (1.0f / (RATE * 0.03f))	/* gain change per frame: full swing in 30 ms */
#define LIVE_TARGET (RATE / 25)		/* live sources: 40 ms buffered */
#define LIVE_KP 0.25			/* ppm per frame of buffer error */
#define LIVE_KI 0.02			/* ppm per frame-second */
#define LIVE_MAX_PPM 2000

enum { C_MEDIA, C_AUX, C_ALARM, C_VOICE, NCLASS };
static const char *const class_name[NCLASS] = { "media", "aux", "alarm", "voice" };

struct src {
	int fd;
	int cls;
	char name[32];
	int rate, ch;
	SpeexResamplerState *rs;
	int16_t ring[RING * CH];
	size_t rd, n;			/* frames in ring */
	int ending, paused;
	uint32_t end_id;
	unsigned long long end_at;	/* device position after its last sample */
	unsigned long long last;	/* device position of its last mixed sample */
	float gain;
	int volume;             /* -1 follows master, otherwise absolute alarm percent */
	float level;
	unsigned long long rx;		/* PCM frames received (debug) */
	int attention;
	unsigned long long since, heard;	/* device position when it began to be audible, and was last */
	unsigned claim;			/* the highest is in front; 0: has not begun */
	int displaced;			/* another media source took over */
	unsigned long long displaced_at;
	int live, primed;		/* live source; buffered up to LIVE_TARGET and playing */
	long long fill_acc;		/* live: sum of buffer levels over this second */
	int fill_cnt;
	double integ;			/* live: PI integrator (frame-seconds) */
	int ppm;			/* live: current rate trim */
};

static struct src *cli[MAXCLI];
static int verbose;
static unsigned long long total;	/* frames handed to ALSA */
static float duck_db = -18;

static void logf_(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}
#define LOG(...) logf_("sound: " __VA_ARGS__)

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}
#define DBG(...) do { if (verbose) LOG(__VA_ARGS__); } while (0)

static snd_pcm_t *open_pcm(const char *dev)
{
	snd_pcm_t *pcm;
	int err;
	if ((err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK)) < 0) {
		LOG("cannot open %s: %s", dev, snd_strerror(err));
		return NULL;
	}
	if ((err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, CH, RATE, 1,
				      LATENCY_US)) < 0) {
		LOG("%s: %s", dev, snd_strerror(err));
		snd_pcm_close(pcm);
		return NULL;
	}
	return pcm;
}

static void done(struct src *s, uint32_t id)
{
	uint8_t b[5] = { 'D' };
	memcpy(b + 1, &id, 4);
	if (send(s->fd, b, sizeof b, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) DBG("%s: reply: %s", s->name, strerror(errno));
}

static uint32_t pkt_id(const uint8_t *buf, size_t len)
{
	uint32_t id = 0;
	if (len >= 4) memcpy(&id, buf + 1, 4);
	return id;
}

static int master = -1, applied = -1;
static int hardware = 1;

static int amplifier(int raw)
{
	if (!hardware) return raw < 0 ? volume_raw(100) : raw;
	snd_ctl_t *ctl;
	if (snd_ctl_open(&ctl, "hw:0", 0) < 0) return -1;
	snd_ctl_elem_value_t *v;
	snd_ctl_elem_value_alloca(&v);
	snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_value_set_name(v, VOLUME_CTL);
	if (raw < 0) {
		if (snd_ctl_elem_read(ctl, v) >= 0) raw = (int)snd_ctl_elem_value_get_integer(v, 0);
	} else {
		snd_ctl_elem_value_set_integer(v, 0, raw);
		snd_ctl_elem_value_set_integer(v, 1, raw);
		if (snd_ctl_elem_write(ctl, v) < 0) raw = -1;
	}
	snd_ctl_close(ctl);
	return raw;
}

/* One dB per TAS5805M step. A muted source must also be silent in the PCM
 * queue, including samples queued just before a louder alarm starts. */
static void levels(void)
{
	if (master < 0) master = applied = amplifier(-1);
	if (master < 0) return;
	int peak = master;
	for (int i = 0; i < MAXCLI; i++) {
		struct src *s = cli[i];
		if (s && s->volume >= 0 && volume_raw(s->volume) > peak) peak = volume_raw(s->volume);
	}
	if (peak != applied) {
		if (amplifier(peak) < 0) LOG("cannot set %s", VOLUME_CTL);
		else applied = peak;
	}
	for (int i = 0; i < MAXCLI; i++) {
		struct src *s = cli[i];
		if (!s) continue;
		int raw = s->volume >= 0 ? volume_raw(s->volume) : master;
		s->level = raw ? powf(10, (raw - peak) / 20.f) : 0;
	}
}

static void drop_src(int i)
{
	struct src *s = cli[i];
	DBG("%s: closed", s->name);
	close(s->fd);
	if (s->rs) speex_resampler_destroy(s->rs);
	cli[i] = NULL;
	if (s->volume >= 0) levels();
	free(s);
}

static size_t room(const struct src *s) { return RING - s->n; }

static void ring_put(struct src *s, const int16_t *st, size_t frames)
{
	if (frames > room(s)) frames = room(s);	/* cannot happen: we only read with room for a full packet */
	size_t wr = (s->rd + s->n) % RING;
	while (frames) {
		size_t k = RING - wr < frames ? RING - wr : frames;
		memcpy(s->ring + wr * CH, st, k * CH * sizeof *st);
		st += k * CH;
		frames -= k;
		s->n += k;
		wr = (wr + k) % RING;
	}
}

/* live sources: ratio in/out = rate / (RATE * (1 - ppm/1e6)); more ppm = fewer output frames = drains faster.
 * Keep both terms below 65536 (~21 ppm steps): speexdsp rescales its phase with a 32-bit muldiv that overflows
 * for larger fractions, and then returns early leaving the phase out of range (segfault in the next process). */
static void set_trim(struct src *s)
{
	if (!s->rs) return;
	spx_uint32_t num = (spx_uint32_t)s->rate, den = (spx_uint32_t)lround(RATE * (1.0 - s->ppm / 1e6));
	if (speex_resampler_set_rate_frac(s->rs, num, den, (spx_uint32_t)s->rate, RATE) != RESAMPLER_ERR_SUCCESS)
		LOG("%s: cannot trim the resampler to %d ppm", s->name, s->ppm);
}

/* once per second per live source: steer the buffer level to LIVE_TARGET */
static void live_control(struct src *s)
{
	if (!s->fill_cnt) return;
	double err = (double)s->fill_acc / s->fill_cnt - LIVE_TARGET;
	s->fill_acc = 0;
	s->fill_cnt = 0;
	s->integ += err;
	double lim = LIVE_MAX_PPM / LIVE_KI;
	if (s->integ > lim) s->integ = lim;
	if (s->integ < -lim) s->integ = -lim;
	double ppm = LIVE_KP * err + LIVE_KI * s->integ;
	if (ppm > LIVE_MAX_PPM) ppm = LIVE_MAX_PPM;
	if (ppm < -LIVE_MAX_PPM) ppm = -LIVE_MAX_PPM;
	if ((int)ppm != s->ppm) {
		s->ppm = (int)ppm;
		set_trim(s);
	}
	DBG("%s: live buffer %.1f ms, trim %d ppm", s->name, (err + LIVE_TARGET) * 1000.0 / RATE, s->ppm);
}

/* PCM packet: to 48 kHz stereo, into the ring */
static void put_pcm(struct src *s, const int16_t *in, size_t frames)
{
	static int16_t st[MAXPKT];
	static int16_t out[MAXPKT * 2 + 512];
	while (frames) {
		size_t n = frames < (sizeof st / sizeof *st) / CH ? frames : (sizeof st / sizeof *st) / CH;
		for (size_t i = 0; i < n; i++) {
			st[2 * i] = in[i * s->ch];
			st[2 * i + 1] = in[i * s->ch + (s->ch > 1)];
		}
		if (s->rate == RATE && !s->live) {
			ring_put(s, st, n);
		} else {
			if (!s->rs) {
				s->rs = speex_resampler_init(CH, (spx_uint32_t)s->rate, RATE, 5, NULL);
				if (!s->rs) return;
				speex_resampler_skip_zeros(s->rs);
				if (s->live) set_trim(s);
			}
			spx_uint32_t ilen = (spx_uint32_t)n, olen = (spx_uint32_t)((sizeof out / sizeof *out) / CH);
			speex_resampler_process_interleaved_int(s->rs, st, &ilen, out, &olen);
			ring_put(s, out, olen);
			if (ilen && ilen < n) n = ilen;
		}
		in += n * s->ch;
		frames -= n;
	}
}

static int content(const struct src *s) { return s->cls <= C_AUX; }

static int audible(const struct src *s)
{
	return s->claim && !s->paused && !s->displaced && total <= s->heard + SILENCE;
}

static void claim(struct src *s)
{
	static unsigned claims;
	s->claim = ++claims;
	s->displaced = 0;
	if (s->cls != C_MEDIA) return;
	for (int i = 0; i < MAXCLI; i++) {
		struct src *o = cli[i];
		if (!o || o == s || o->cls != C_MEDIA || !o->claim || o->displaced || o->paused) continue;
		o->displaced = 1;
		o->displaced_at = total + 1;
		LOG("%s takes over from %s", s->name, o->name);
		if (send(o->fd, "X", 1, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) DBG("%s: X: %s", o->name, strerror(errno));
	}
}

/* aux and media: who is in front depends on who began last */
static void listen_to(struct src *s, const int16_t *x, size_t samples)
{
	size_t i = 0;
	while (i < samples && x[i] <= QUIET && x[i] >= -QUIET) i++;
	if (i == samples) return;
	if (!s->since || total > s->heard + SILENCE) {
		s->since = total + 1;	/* never 0 */
		if (!s->displaced) s->claim = 0;
	}
	s->heard = total;
	if (s->displaced ? s->since <= s->displaced_at : s->claim) return;	/* goes on */
	if (s->live && s->cls == C_MEDIA && total < s->since + SERIOUS)
		for (int k = 0; k < MAXCLI; k++)
			if (cli[k] && cli[k] != s && cli[k]->cls == C_MEDIA && audible(cli[k])) return;
	claim(s);
}

static void flush_src(struct src *s)
{
	s->rd = s->n = 0;
	s->paused = 0;
	if (s->rs) speex_resampler_reset_mem(s->rs);
}

/* ring frames one packet can need after resampling (packets carry at most 100 ms; longer ones are cut) */
#define NEED (RATE / 10 + 128)

static int handle(struct src *s)
{
	/* received one byte into an aligned buffer, so the PCM after the type byte is 16-bit aligned */
	static uint8_t raw[MAXPKT + 1] __attribute__((aligned(4)));
	uint8_t *buf = raw + 1;
	ssize_t r = recv(s->fd, buf, MAXPKT, MSG_DONTWAIT);
	if (r == 0) return -1;
	if (r < 0) return errno == EAGAIN || errno == EINTR ? 0 : -1;
	size_t len = (size_t)r - 1;
	switch (buf[0]) {
	case 'V':
		if (len == 1 && buf[1] <= 100) { master = volume_raw(buf[1]); levels(); }
		break;
	case 'H': {
		buf[r < (ssize_t)MAXPKT ? r : r - 1] = 0;
		cJSON *j = cJSON_Parse((char *)buf + 1);
		const char *c = cJSON_GetStringValue(cJSON_GetObjectItem(j, "class"));
		const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(j, "name"));
		s->live = cJSON_IsTrue(cJSON_GetObjectItem(j, "live"));
		for (int i = 0; c && i < NCLASS; i++)
			if (!strcmp(c, class_name[i])) s->cls = i;
		if (n) snprintf(s->name, sizeof s->name, "%s", n);
		cJSON *v = cJSON_GetObjectItem(j, "volume");
		s->volume = s->cls == C_ALARM && cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble <= 100
			? v->valueint : -1;
		levels();
		cJSON_Delete(j);
		LOG("%s: %s%s source", s->name, s->live ? "live " : "", class_name[s->cls]);
		break;
	}
	case 'F':
		if (len >= 5) {
			uint32_t rate;
			memcpy(&rate, buf + 1, 4);
			int ch = buf[5];
			if (rate >= 4000 && rate <= 192000 && ch >= 1 && ch <= 8) {
				if ((int)rate != s->rate && s->rs) { speex_resampler_destroy(s->rs); s->rs = NULL; }
				s->rate = (int)rate;
				s->ch = ch;
			}
		}
		break;
	case 'P':
		if (len >= 2 * (size_t)s->ch) {
			s->ending = 0;
			size_t f = len / 2 / (size_t)s->ch, max = (size_t)s->rate / 10;
			if (!s->rx) DBG("%s: audio %d Hz x%d", s->name, s->rate, s->ch);
			s->rx += f;
			if (content(s)) listen_to(s, (const int16_t *)(buf + 1), (f < max ? f : max) * (size_t)s->ch);
			put_pcm(s, (const int16_t *)(buf + 1), f < max ? f : max);
		}
		break;
	case 'E':
		s->ending = 1;
		s->end_id = pkt_id(buf, len);
		DBG("%s: end %u after %llu frames", s->name, s->end_id, s->rx);
		s->rx = 0;
		s->end_at = 0;	/* set once the ring has drained */
		break;
	case 'S':
		flush_src(s);
		s->ending = 0;
		s->since = s->claim = 0;
		s->displaced = 0;
		done(s, pkt_id(buf, len));
		break;
	case 'Z':
		DBG("%s: pause", s->name);
		s->paused = 1;
		break;
	case 'R':
		s->paused = 0;
		if (content(s)) { s->since = s->heard = total + 1; claim(s); }
		break;
	case 'A':
		s->attention = len == 1 && buf[1];
		break;
	}
	return 0;
}

static int accept_cli(int lfd)
{
	int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0) return -1;
	for (int i = 0; i < MAXCLI; i++) {
		if (cli[i]) continue;
		struct src *s = calloc(1, sizeof *s);
		if (!s) break;
		s->fd = fd;
		s->cls = C_MEDIA;
		s->volume = -1;
		s->level = master == 0 ? 0 : master < 0 || applied <= master ? 1 : powf(10, (master - applied) / 20.f);
		s->rate = RATE;
		s->ch = CH;
		snprintf(s->name, sizeof s->name, "client%d", fd);
		cli[i] = s;
		return 0;
	}
	LOG("too many clients");
	close(fd);
	return -1;
}

/* mix one period into out */
static void mix(int16_t *out, float duck)
{
	static int32_t acc[PERIOD * CH];
	memset(acc, 0, sizeof acc);
	int top = -1;
	const struct src *front = NULL;		/* of aux and media */
	for (int i = 0; i < MAXCLI; i++) {
		struct src *s = cli[i];
		if (!s || s->paused) continue;
		if (!s->attention && !s->n && !(s->last && total < s->last + HOLD)) continue;
		if (!content(s)) { if (s->cls > top) top = s->cls; }
		else if (audible(s) && (!front || s->claim > front->claim)) front = s;
	}
	for (int i = 0; i < MAXCLI; i++) {
		struct src *s = cli[i];
		if (!s || !s->live || s->paused) continue;
		/* an ended stream plays out whatever is left, however little */
		if (!s->primed && (s->n >= LIVE_TARGET || (s->ending && s->n))) s->primed = 1;
		if (s->primed && !s->n) { s->primed = 0; DBG("%s: live underrun", s->name); }
		if (s->primed) {
			s->fill_acc += (long long)s->n;
			if (++s->fill_cnt >= RATE / PERIOD) live_control(s);
		}
	}
	for (int i = 0; i < MAXCLI; i++) {
		struct src *s = cli[i];
		if (!s || s->paused || !s->n || (s->live && !s->primed)) continue;
		float target = s->displaced ? 0 : s->cls < top || (content(s) && front && s != front) ? duck : 1.0f;
		size_t k = s->n < PERIOD ? s->n : PERIOD;
		for (size_t f = 0; f < k; f++) {
			if (s->gain < target) { s->gain += RAMP; if (s->gain > target) s->gain = target; }
			else if (s->gain > target) { s->gain -= RAMP; if (s->gain < target) s->gain = target; }
			const int16_t *x = s->ring + ((s->rd + f) % RING) * CH;
			float gain = s->gain * s->level;
			acc[2 * f] += (int32_t)lrintf(x[0] * gain);
			acc[2 * f + 1] += (int32_t)lrintf(x[1] * gain);
		}
		s->rd = (s->rd + k) % RING;
		s->n -= k;
		s->last = total + k;
	}
	for (int i = 0; i < PERIOD * CH; i++)
		out[i] = (int16_t)(acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i]);
}

static volatile sig_atomic_t quit;
static void on_sig(int sig) { (void)sig; quit = 1; }

int main(int argc, char **argv)
{
	const char *dev = "plughw:0,0", *path = "/run/lx06/sound.sock";
	int o, use_syslog = 0;
	while ((o = getopt(argc, argv, "d:s:g:vL")) != -1) {
		switch (o) {
		case 'd': dev = optarg; break;
		case 's': path = optarg; break;
		case 'g': duck_db = strtof(optarg, NULL); break;
		case 'v': verbose = 1; break;
		case 'L': use_syslog = 1; break;
		default:
			fprintf(stderr, "usage: lx06-sound [-d pcm] [-s socket] [-g duck_db] [-v] [-L]\n");
			return 2;
		}
	}
	if (use_syslog) {	/* stderr -> logger (busybox), like the other lx06 daemons */
		FILE *lg = popen("exec logger -t lx06-sound", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	hardware = strcmp(dev, "null") != 0;
	float duck = powf(10.0f, duck_db / 20.0f);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	mkdir("/run/lx06", 0755);
	unlink(path);
	int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof a) || listen(lfd, 8)) {
		LOG("%s: %s", path, strerror(errno));
		return 1;
	}
	chmod(path, 0660);

	snd_pcm_t *pcm = NULL;
	static int16_t out[PERIOD * CH];
	LOG("ready on %s, output %s, duck %.0f dB", path, dev, duck_db);
	/* silence is mixed while idle too, so the output always advances; if it does not, the device is stuck
	 * (seen once after boot: every source queued forever and nothing played): reopen it */
	unsigned long long seen = 0;
	double moved = 0;
	while (!quit) {
		if (!pcm) {
			pcm = open_pcm(dev);
			if (!pcm) { sleep(1); continue; }
			total = seen = 0;
			moved = now_s();
			for (int i = 0; i < MAXCLI; i++) if (cli[i]) cli[i]->last = 0, cli[i]->end_at = 0, cli[i]->heard = 0, cli[i]->displaced_at = 0;
		}
		struct pollfd p[1 + MAXCLI + 8];
		int idx[MAXCLI], n = 0;
		p[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
		for (int i = 0; i < MAXCLI; i++) {
			idx[i] = -1;
			/* only read a source with room for a whole packet (backpressure through the socket) */
			if (cli[i] && room(cli[i]) >= NEED) {
				idx[i] = n;
				p[n++] = (struct pollfd){ .fd = cli[i]->fd, .events = POLLIN };
			} else if (cli[i]) {
				idx[i] = n;	/* still notice hangups */
				p[n++] = (struct pollfd){ .fd = cli[i]->fd, .events = 0 };
			}
		}
		int pc = snd_pcm_poll_descriptors_count(pcm);
		if (pc > 8) pc = 8;
		int pi = n;
		snd_pcm_poll_descriptors(pcm, p + n, (unsigned)pc);
		n += pc;
		if (poll(p, (nfds_t)n, 1000) < 0 && errno != EINTR) break;

		if (p[0].revents & POLLIN) accept_cli(lfd);
		for (int i = 0; i < MAXCLI; i++) {
			if (!cli[i] || idx[i] < 0) continue;
			short re = p[idx[i]].revents;
			if ((re & POLLIN) && handle(cli[i]) < 0) { drop_src(i); continue; }
			if (!(re & POLLIN) && (re & (POLLHUP | POLLERR))) drop_src(i);
		}

		unsigned short pre = 0;
		snd_pcm_poll_descriptors_revents(pcm, p + pi, (unsigned)pc, &pre);
		/* at most one buffer per wakeup, so sockets are served even if the device never fills (e.g. "null") */
		for (int k = 0; k < LATENCY_US / 1000 * (RATE / 1000) / PERIOD + 1; k++) {
			snd_pcm_sframes_t av = snd_pcm_avail_update(pcm);
			if (av < 0) {
				LOG("output: %s, recovering", snd_strerror((int)av));
				if (snd_pcm_recover(pcm, (int)av, 1) < 0) { snd_pcm_close(pcm); pcm = NULL; break; }
				continue;
			}
			if (av < PERIOD) break;
			mix(out, duck);
			snd_pcm_sframes_t w = snd_pcm_writei(pcm, out, PERIOD);
			if (w < 0) {
				if (w == -EAGAIN) break;
				LOG("output: %s, recovering", snd_strerror((int)w));
				if (snd_pcm_recover(pcm, (int)w, 1) < 0) { snd_pcm_close(pcm); pcm = NULL; break; }
				continue;
			}
			total += (unsigned long long)w;
		}
		if (!pcm) continue;
		if (snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED) snd_pcm_start(pcm);
		double t = now_s();
		if (total != seen) { seen = total; moved = t; }
		else if (t - moved > 2) {
			LOG("output stalled (state %s, avail %ld), reopening", snd_pcm_state_name(snd_pcm_state(pcm)),
			    (long)snd_pcm_avail(pcm));
			snd_pcm_close(pcm);
			pcm = NULL;
			continue;
		}

		/* finished streams: the ring is empty and the device has played past the last sample */
		snd_pcm_sframes_t delay = 0;
		if (snd_pcm_delay(pcm, &delay) < 0 || delay < 0) delay = 0;
		unsigned long long played = total > (unsigned long long)delay ? total - (unsigned long long)delay : 0;
		for (int i = 0; i < MAXCLI; i++) {
			struct src *s = cli[i];
			if (!s || !s->ending || s->n) continue;
			if (!s->end_at) s->end_at = s->last > 0 ? s->last : total;
			if (played >= s->end_at) {
				s->ending = 0;
				s->end_at = 0;
				DBG("%s: played out %u", s->name, s->end_id);
				done(s, s->end_id);
			}
		}
	}
	for (int i = 0; i < MAXCLI; i++) if (cli[i]) drop_src(i);
	if (pcm) snd_pcm_close(pcm);
	unlink(path);
	return 0;
}
