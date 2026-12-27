/* lx06-ir: infrared for the Mi Home remotes (the stock miio_helper ir methods + mico_ir_agent), behind
 * lx06-miot.
 *
 *   miIO.ir_play        {"code":<cloud code>, "freq":38000, "length":N, ...}  -> ["ok"]
 *   miIO.ir_play_batch  the same with codes separated by '|' after decoding, "interval" ms apart (<= 100)
 *   miIO.ir_learn       {"key":K} -> ["ok"]; listens up to 60 s for one frame (at least 10 durations)
 *   miIO.ir_learn_stop  {"key":K} -> ["ok"] while learning K
 *   miIO.ir_read        {"key":K} -> {"key":K,"code":<cloud code>} once learned ("" while still learning,
 *                       error -5003 after a timeout, -9950 for another key; codes as strings, as stock)
 *
 *   miIO.ir_hold        {"ac_key":K, "ms":N} -> ["ok"]; ours, not stock: the next code that comes for the air
 *                       conditioner setting K within N ms is reported but not sent. The cloud names K only
 *                       when asked with send_key, so what the user does is never held
 *
 * Codes: ircode.c. Sent with the mainline LIRC interface (meson-ir-tx on GPIOAO_7): the carrier
 * by ioctl, then the mark/space durations; a trailing space (the gap after a frame) is waited out between
 * codes instead of being sent. Learning reads the receiver (meson-ir) in mode2; a frame ends
 * after the driver's timeout (125 ms of silence), which becomes its trailing space, like the stock driver's.
 *
 * Every code that comes with miIO.ir_play* is reported as local.ir {"code":<cloud code>,"freq":N}, with "ac_key"
 * if it had one and "held":true if it was not sent.
 *
 *   lx06-ir -t <code> [-l length] [-f freq] [-n]   decode (and with -n only print) a cloud code
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/lirc.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "ircode.h"

#define MAX_DUR 1024		/* LIRC's limit per write */
#define DEF_FREQ 38000
#define LEARN_MS 60000
#define LEARN_MIN 10
#define E_TIMEOUT -5003
#define E_OTHER -9950
#define E_GENERAL -10000

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* learning: one key at a time, as the stock agent */
static struct {
	enum { L_IDLE, L_LEARNING, L_DONE, L_TIMEOUT } state;
	char key[32];
	int fd;
	long long deadline;
	uint32_t d[MAX_DUR + 1];
	size_t n;
	char *text;
} L = { .fd = -1 };

static const char *lirc_dev, *lirc_rx, *bus_path = "/run/lx06/miot.sock";
static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static void msleep(long ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
	while (nanosleep(&t, &t) && errno == EINTR) {}
}

/* The transmitter (LIRC_CAN_SEND_PULSE) or the receiver (LIRC_CAN_REC_MODE2): which is number 0 is up to the kernel.
 * `dev` if one was named. */
static int lirc_open(const char *dev, unsigned can, int flags)
{
	char p[16];
	for (int i = 0; !dev && i < 4; i++) {
		unsigned has = 0;
		snprintf(p, sizeof p, "/dev/lirc%d", i);
		int fd = open(p, flags | O_CLOEXEC);
		if (fd < 0) continue;
		if (!ioctl(fd, LIRC_GET_FEATURES, &has) && (has & can)) return fd;
		close(fd);
	}
	int fd = dev ? open(dev, flags | O_CLOEXEC) : -1;
	if (fd < 0) fprintf(stderr, "ir: %s: %s\n", dev ? dev : can == LIRC_CAN_SEND_PULSE ? "transmitter" : "receiver",
			    dev ? strerror(errno) : "not found");
	return fd;
}

/* send every code in text; 0 or -1 */
static int transmit(const char *text, int freq, int interval_ms)
{
	int fd = lirc_open(lirc_dev, LIRC_CAN_SEND_PULSE, O_WRONLY);
	if (fd < 0) return -1;
	unsigned carrier = freq > 0 ? (unsigned)freq : DEF_FREQ;
	if (ioctl(fd, LIRC_SET_SEND_CARRIER, &carrier)) fprintf(stderr, "ir: carrier %u: %s\n", carrier, strerror(errno));
	static uint32_t d[MAX_DUR + 1];
	int rc = 0, codes = 0;
	for (const char *s = text; *s && !quit;) {
		size_t n = ircode_parse(s, &s, d, MAX_DUR + 1);
		if (!n) continue;
		if (n > MAX_DUR) { fprintf(stderr, "ir: code with %zu durations, too long\n", n); rc = -1; continue; }
		uint32_t gap = 0;
		if (n % 2 == 0) gap = d[--n];	/* ends with a space: not sent, waited for */
		if (codes++ && interval_ms > 0) msleep(interval_ms);
		ssize_t w = write(fd, d, n * sizeof d[0]);
		if (w != (ssize_t)(n * sizeof d[0])) {
			fprintf(stderr, "ir: send failed (%s)\n", w < 0 ? strerror(errno) : "short write");
			rc = -1;
		}
		if (*s && gap) msleep(gap / 1000 > 200 ? 200 : gap / 1000);
	}
	close(fd);
	return rc;
}

/* takes ownership of text */
static int play_text(char *text, int batch, int freq, int interval, char *why, size_t whylen)
{
	int ncodes = 1, ndur = 0;
	for (const char *p = text; *p; p++) {
		ncodes += *p == '|';
		ndur += *p == ',';
	}
	fprintf(stderr, "ir: %s: %d code(s), %d durations, %d Hz\n", batch ? "play_batch" : "play", ncodes,
		ndur + ncodes, freq);
	int rc = transmit(text, freq, interval);
	free(text);
	if (rc) snprintf(why, whylen, "ir send failed");
	return rc;
}

static void bus_send(cJSON *m);

/* codes to keep to ourselves */
static struct { char key[32]; long long until; } holds[8];

static int hold(const char *key, int ms)
{
	if (!*key || strlen(key) >= sizeof holds[0].key || ms <= 0) return -1;
	for (size_t i = 0; i < sizeof holds / sizeof holds[0]; i++) {
		if (holds[i].until > now_ms() && strcmp(holds[i].key, key)) continue;
		snprintf(holds[i].key, sizeof holds[i].key, "%s", key);
		holds[i].until = now_ms() + ms;
		return 0;
	}
	return -1;
}

/* is this one to be held? */
static int held(const char *key)
{
	for (size_t i = 0; i < sizeof holds / sizeof holds[0]; i++)
		if (holds[i].until > now_ms() && !strcmp(holds[i].key, key)) {
			holds[i].until = 0;
			return 1;
		}
	return 0;
}

static int play(const cJSON *params, int batch, char *why, size_t whylen)
{
	const cJSON *code = cJSON_GetObjectItem(params, "code");
	if (!cJSON_IsString(code)) code = cJSON_GetObjectItem(params, "codes");
	if (!cJSON_IsString(code)) { snprintf(why, whylen, "params without code"); return -1; }
	const cJSON *jl = cJSON_GetObjectItem(params, "length"), *jf = cJSON_GetObjectItem(params, "freq"),
		    *ji = cJSON_GetObjectItem(params, "interval");
	int length = cJSON_IsNumber(jl) ? jl->valueint : -1, freq = cJSON_IsNumber(jf) ? jf->valueint : DEF_FREQ;
	int interval = cJSON_IsNumber(ji) ? ji->valueint : 100;
	if (interval > 100 || interval < 0) interval = 100;
	char *text = ircode_decode(code->valuestring, ircode_window(length));
	if (!text) { snprintf(why, whylen, "ir code decode failed"); return -1; }
	/* Tell the subscribers what was sent, re-encoded with the default window so it replays without the
	 * "length" hint: the agent remembers the codes Xiaomi picks for a remote. */
	char *norm = ircode_encode(text);
	const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(params, "ac_key"));
	int rc = 0, keep = key && held(key);
	if (keep) free(text);
	else rc = play_text(text, batch, freq, interval, why, whylen);
	if (!rc && norm) {
		cJSON *m = cJSON_CreateObject(), *p = cJSON_AddObjectToObject(m, "params");
		cJSON_AddStringToObject(m, "method", "local.ir");
		cJSON_AddStringToObject(p, "code", norm);
		cJSON_AddNumberToObject(p, "freq", freq);
		if (key) cJSON_AddStringToObject(p, "ac_key", key);
		if (keep) cJSON_AddTrueToObject(p, "held");
		bus_send(m);
		cJSON_Delete(m);
	}
	free(norm);
	return rc;
}

/* ---- learning ---- */

static void learn_close(void)
{
	if (L.fd >= 0) close(L.fd);
	L.fd = -1;
	L.n = 0;
}

static int learn_start(const char *key)
{
	learn_close();
	free(L.text);
	L.text = NULL;
	L.fd = lirc_open(lirc_rx, LIRC_CAN_REC_MODE2, O_RDONLY | O_NONBLOCK);
	if (L.fd < 0) { L.state = L_IDLE; return -1; }
	unsigned mode = LIRC_MODE_MODE2;
	if (ioctl(L.fd, LIRC_SET_REC_MODE, &mode)) fprintf(stderr, "ir: mode2: %s\n", strerror(errno));
	unsigned on = 1;
	ioctl(L.fd, LIRC_SET_REC_TIMEOUT_REPORTS, &on);
	snprintf(L.key, sizeof L.key, "%s", key);
	L.state = L_LEARNING;
	L.deadline = now_ms() + LEARN_MS;
	fprintf(stderr, "ir: learning\n");
	return 0;
}

/* a frame ended (receiver timeout = trailing silence): keep it if it is long enough */
static void learn_frame(uint32_t gap)
{
	if (L.n < LEARN_MIN) { L.n = 0; return; }	/* noise, a stray blip: keep listening */
	L.d[L.n++] = gap;
	size_t cap = L.n * 8 + 1, o = 0;
	char *t = malloc(cap);
	if (!t) { L.n = 0; return; }
	for (size_t i = 0; i < L.n; i++) o += (size_t)snprintf(t + o, cap - o, i ? ",%u" : "%u", L.d[i]);
	fprintf(stderr, "ir: learned a frame of %zu durations\n", L.n);
	learn_close();
	L.text = t;
	L.state = L_DONE;
}

static void learn_read(void)
{
	uint32_t v[64];
	ssize_t r = read(L.fd, v, sizeof v);
	if (r <= 0) return;
	for (size_t i = 0; i < (size_t)r / 4 && L.state == L_LEARNING; i++) {
		unsigned type = v[i] & LIRC_MODE2_MASK, val = v[i] & LIRC_VALUE_MASK;
		if (type == LIRC_MODE2_PULSE) {
			if (L.n % 2 == 1) { L.d[L.n - 1] += val; continue; }	/* two marks in a row: join */
			if (L.n >= MAX_DUR - 1) { L.n = 0; continue; }
			L.d[L.n++] = val;
		} else if (type == LIRC_MODE2_SPACE) {
			if (!L.n) continue;	/* silence before the frame */
			if (L.n % 2 == 0) { L.d[L.n - 1] += val; continue; }
			L.d[L.n++] = val;
		} else if (type == LIRC_MODE2_TIMEOUT) {
			if (L.n % 2 == 0 && L.n) L.n--;	/* drop a space measured up to the timeout */
			if (L.n) learn_frame(val ? val : 125000);
		}
	}
}

static void learn_tick(void)
{
	if (L.state == L_LEARNING && now_ms() >= L.deadline) {
		fprintf(stderr, "ir: learning timed out\n");
		learn_close();
		L.state = L_TIMEOUT;
	}
}

/* ---- bus ---- */

static int bus = -1;

static void bus_send(cJSON *m)
{
	char *s = cJSON_PrintUnformatted(m);
	if (s && bus >= 0) send(bus, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT);
	free(s);
}

/* errors as the stock helper sends them for the ir methods: the code as a string */
static void reply_ir_error(const cJSON *id, int code)
{
	char c[16];
	snprintf(c, sizeof c, "%d", code);
	cJSON *r = cJSON_CreateObject(), *e;
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
	e = cJSON_AddObjectToObject(r, "error");
	cJSON_AddStringToObject(e, "code", c);
	cJSON_AddStringToObject(e, "message", code == E_TIMEOUT ? "learn timeout!" : code == E_OTHER ? "learn other error!"
									    : "general error");
	bus_send(r);
	cJSON_Delete(r);
}

static void reply(const cJSON *id, int code, const char *message)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
	if (!message) {
		cJSON_AddItemToArray(cJSON_AddArrayToObject(r, "result"), cJSON_CreateString("ok"));
	} else {
		cJSON *e = cJSON_AddObjectToObject(r, "error");
		cJSON_AddNumberToObject(e, "code", code);
		cJSON_AddStringToObject(e, "message", message);
	}
	bus_send(r);
	cJSON_Delete(r);
}

static void bus_msg(const cJSON *m)
{
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	const cJSON *id = cJSON_GetObjectItem(m, "id"), *params = cJSON_GetObjectItem(m, "params");
	if (!method || !id || !strncmp(method, "local.", 6)) return;
	if (!strcmp(method, "miIO.ir_play") || !strcmp(method, "miIO.ir_play_batch")) {
		char why[64];
		/* the stock agent queues the code and answers right away: answer first, then send */
		if (!cJSON_IsString(cJSON_GetObjectItem(params, "code")) && !cJSON_IsString(cJSON_GetObjectItem(params, "codes"))) {
			reply(id, -5001, "params without code");
			return;
		}
		reply(id, 0, NULL);
		if (play(params, method[11] == '_', why, sizeof why)) fprintf(stderr, "ir: %s\n", why);
		return;
	}
	if (!strcmp(method, "miIO.ir_hold")) {
		const char *k = cJSON_GetStringValue(cJSON_GetObjectItem(params, "ac_key"));
		const cJSON *ms = cJSON_GetObjectItem(params, "ms");
		if (hold(k ? k : "", cJSON_IsNumber(ms) ? ms->valueint : 0)) reply(id, -5001, "cannot hold");
		else reply(id, 0, NULL);
		return;
	}
	const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(params, "key"));
	if (!strcmp(method, "miIO.ir_learn")) {
		if (!key) { reply_ir_error(id, E_GENERAL); return; }
		if (learn_start(key)) reply_ir_error(id, E_GENERAL);
		else reply(id, 0, NULL);
	} else if (!strcmp(method, "miIO.ir_learn_stop")) {
		if (!key || L.state != L_LEARNING || strcmp(key, L.key)) { reply_ir_error(id, E_GENERAL); return; }
		learn_close();
		L.state = L_IDLE;
		fprintf(stderr, "ir: learning stopped\n");
		reply(id, 0, NULL);
	} else if (!strcmp(method, "miIO.ir_read")) {
		if (!key) { reply_ir_error(id, E_GENERAL); return; }
		if (strcmp(key, L.key) || L.state == L_IDLE) { reply_ir_error(id, E_OTHER); return; }
		if (L.state == L_TIMEOUT) { reply_ir_error(id, E_TIMEOUT); return; }
		char *code = L.state == L_DONE ? ircode_encode(L.text) : NULL;
		cJSON *r = cJSON_CreateObject(), *res;
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		res = cJSON_AddObjectToObject(r, "result");
		cJSON_AddStringToObject(res, "key", key);
		cJSON_AddStringToObject(res, "code", code ? code : "");	/* "" while still listening */
		bus_send(r);
		cJSON_Delete(r);
		if (L.state == L_DONE) {	/* handed out once, as stock */
			fprintf(stderr, "ir: learned code read (%zu chars)\n", code ? strlen(code) : 0);
			free(L.text);
			L.text = NULL;
			L.state = L_IDLE;
		}
		free(code);
	} else {
		reply(id, -32601, "method not supported");
	}
}

static int bus_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", bus_path);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	bus = fd;
	cJSON *m = cJSON_CreateObject(), *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(m, "id", 1);
	cJSON_AddStringToObject(m, "method", "local.register");
	cJSON_AddStringToObject(p, "name", "ir");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "methods"), cJSON_CreateString("miIO.ir_*"));
	bus_send(m);
	cJSON_Delete(m);
	fprintf(stderr, "ir: on the bus\n");
	return 0;
}

static int test(const char *code, int length, int freq, int dry)
{
	char *text = ircode_decode(code, ircode_window(length));
	if (!text) { fprintf(stderr, "ir: decode failed\n"); return 1; }
	printf("%s\n", text);
	int rc = dry ? 0 : transmit(text, freq, 100);
	free(text);
	return rc ? 1 : 0;
}

/* -S: stderr goes to syslog, one message per line. A child drains the pipe and exits on EOF,
 * that is when the daemon is gone. */
static void log_to_syslog(void)
{
	int p[2];
	if (pipe(p)) return;
	pid_t pid = fork();
	if (pid < 0) { close(p[0]); close(p[1]); return; }
	if (pid == 0) {
		close(p[1]);
		signal(SIGTERM, SIG_IGN);	/* outlive the daemon's process group long enough to log its last lines */
		openlog("lx06-ir", 0, LOG_DAEMON);
		char line[512], buf[256];
		size_t len = 0;
		ssize_t n;
		while ((n = read(p[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR))
			for (ssize_t i = 0; i < n; i++) {
				if (buf[i] != '\n') {
					if (len < sizeof line - 1) line[len++] = buf[i];
					continue;
				}
				line[len] = 0;
				syslog(LOG_INFO, "%s", line);
				len = 0;
			}
		_exit(0);
	}
	close(p[0]);
	dup2(p[1], 2);
	close(p[1]);
}

int main(int argc, char **argv)
{
	const char *tcode = NULL;
	int opt, length = -1, freq = DEF_FREQ, dry = 0, learn_only = 0;
	while ((opt = getopt(argc, argv, "t:l:f:nd:r:b:LSh")) != -1) {
		if (opt == 't') tcode = optarg;
		else if (opt == 'l') length = atoi(optarg);
		else if (opt == 'f') freq = atoi(optarg);
		else if (opt == 'n') dry = 1;
		else if (opt == 'd') lirc_dev = optarg;
		else if (opt == 'r') lirc_rx = optarg;
		else if (opt == 'L') learn_only = 1;
		else if (opt == 'b') bus_path = optarg;
		else if (opt == 'S') log_to_syslog();
		else {
			fprintf(stderr, "usage: lx06-ir [-d /dev/lircN] [-b miot.sock] [-S]   (-S: log to syslog)\n"
					"       lx06-ir -t <cloud code> [-l length] [-f freq] [-n]   decode and send (-n: only print)\n"
					"       lx06-ir -L [-r /dev/lircN]   learn one frame (60 s), print it and its cloud code\n");
			return opt == 'h' ? 0 : 2;
		}
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (tcode) return test(tcode, length, freq, dry);
	if (learn_only) {
		if (learn_start("cli")) return 1;
		while (L.state == L_LEARNING) {
			struct pollfd p = { .fd = L.fd, .events = POLLIN };
			if (poll(&p, 1, 500) > 0) learn_read();
			learn_tick();
		}
		if (L.state != L_DONE) return 1;
		char *code = ircode_encode(L.text);
		printf("%s\n%s\n", L.text, code ? code : "");
		free(code);
		return 0;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);
	char *buf = malloc(65537);
	if (!buf) return 1;
	while (!quit) {
		if (bus < 0 && bus_connect()) { msleep(3000); continue; }
		struct pollfd p[2] = { { .fd = bus, .events = POLLIN }, { .fd = L.fd, .events = POLLIN } };
		int n = poll(p, 2, 500);
		learn_tick();
		if (n <= 0) continue;
		if (L.fd >= 0 && p[1].revents) learn_read();
		if (!p[0].revents) continue;
		ssize_t r = recv(bus, buf, 65536, 0);
		if (r <= 0) {
			if (r < 0 && errno == EINTR) continue;
			fprintf(stderr, "ir: lx06-miot went away\n");
			close(bus);
			bus = -1;
			msleep(2000);
			continue;
		}
		buf[r] = 0;
		cJSON *m = cJSON_Parse(buf);
		if (m) bus_msg(m);
		cJSON_Delete(m);
	}
	free(buf);
	if (bus >= 0) close(bus);
	return 0;
}
