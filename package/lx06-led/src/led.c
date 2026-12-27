/*
 * lx06-led: the only writer of the LED ring (AW20054, 18 RGB LEDs, /sys/class/leds/{red,green,blue}:ring-N;
 * ring-0 is top centre at the mute key, indices run clockwise, 20 degrees apart).
 *
 *   lx06-led [-d] [-a offset] [-c] [-s socket] [-v] [-L]     daemon
 *
 * Direction: LED = offset + angle/20 (-c: offset - angle/20, audiod's angle counter-clockwise). Calibrated on the
 * board: audiod's angles run counter-clockwise against the LED order and 0 degrees faces the play key, so the
 * defaults are offset 9, counter-clockwise (left/right agree, top/bottom were mirrored with 0/clockwise).
 *   lx06-led <command...>                               send one command to the daemon
 *
 * Commands (one datagram each, from the hooks):
 *   wake <angle|-1>        wake word; angle = lx06-audiod's direction in degrees, -1 = unknown (manual wake)
 *   capture-end            clear a remaining direction arc when audiod finishes an utterance
 *   state idle|listening|thinking|speaking|executing|confirm|error
 *   mute 0|1               microphones muted (lx06-audiod)
 *   volume <0-100>         show the level for a moment
 *   setup 0|1              network setup mode
 *   boot 0|1|2             1 starting up (ends by itself after 30 s), 2 the start-up sound plays, 0 done
 *   night 0|1              dim everything (night mode "light")
 *
 * Layers, highest first: setup > mute > volume > voice state > boot. The effects follow the stock ledserver's LX06
 * variants (light_NN_lx06): colours and timing are from its tables; e.g. the wake effect is a blue ring
 * (20,4,101) with a bright (170,255,255) arc towards the speaker, thinking spins two arcs at 20 ms per LED,
 * speaking breathes towards (108,162,153) over 1.8 s, mute ramps two red arcs (top and bottom) to (200,0,20),
 * setup ramps the ring to orange (255,30,0). Extended assistant states use a
 * single fast cyan chase for command execution, an amber pulse for pending
 * confirmation, and a red double-flash for errors.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define N 18
#define FRAME_MS 20
#define BOOT_LIMIT 30.0		/* no network: do not spin for ever */
#define CAPTURE_LIMIT 16.0	/* audiod's default max utterance (15 s) plus scheduling margin */

struct rgb { int r, g, b; };

static const struct rgb BASE = { 20, 4, 101 };		/* stock 0x2814c */
static const struct rgb HIGH = { 170, 255, 255 };	/* stock 0x28174 */
static const struct rgb OFF = { 0, 0, 0 };
static const struct rgb AMBER = { 255, 150, 0 };
static const struct rgb RED = { 220, 0, 0 };

enum voice { V_IDLE, V_WAKE, V_LISTEN, V_THINK, V_SPEAK, V_EXECUTE, V_CONFIRM, V_ERROR };

static struct {
	enum voice voice;
	double voice_t;		/* when the voice state began */
	int pos;		/* LED index the speaker is at, -1 = unknown */
	int mute;
	double mute_t;
	int volume;
	double volume_t;	/* last volume change, 0 = none */
	int setup;
	double setup_t;
	int boot;		/* 0 off, 1 starting, 2 start-up sound */
	double boot_t;
	int night;
	int offset;		/* LED index of audiod's angle 0 */
	int ccw;		/* audiod's angle grows counter-clockwise (against the LED order) */
} st = { .pos = -1, .offset = 9, .ccw = 1 };

static int fds[N][3];
static int cur[N][3];
static int verbose;
static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static struct rgb scale(struct rgb c, double k)
{
	return (struct rgb){ (int)lround(c.r * k), (int)lround(c.g * k), (int)lround(c.b * k) };
}

static int wrap(int i) { return ((i % N) + N) % N; }

/* ---- effects: fill f[] for time t (seconds since the layer began) ---- */

static void fill(struct rgb *f, struct rgb c) { for (int i = 0; i < N; i++) f[i] = c; }

static void fx_wake(struct rgb *f, double t, int pos)
{
	if (pos < 0) {	/* stock light_09: the whole ring fades up in 10 steps of 50 ms */
		int k = t >= 0.5 ? 10 : (int)(t / 0.05) + 1;
		fill(f, (struct rgb){ 9 * k, 24 * k, 5 * k });
		return;
	}
	/* stock light_01: blue ring, a bright arc grows around the speaker's direction in 10 ms steps */
	fill(f, BASE);
	int w = t >= 0.05 ? 2 : (int)(t / 0.01) / 2;
	for (int d = -w; d <= w; d++) f[wrap(pos + d)] = HIGH;
}

static void fx_think(struct rgb *f, double t, int pos)
{
	/* stock light_02: two bright pairs on opposite sides chase round the blue ring, one LED per 20 ms */
	fill(f, BASE);
	int s = (int)(t / 0.02) + (pos < 0 ? 0 : pos);
	for (int k = 0; k < 2; k++) {
		f[wrap(s + k * 9)] = HIGH;
		f[wrap(s + k * 9 + 1)] = HIGH;
	}
}

static void fx_speak(struct rgb *f, double t)
{
	/* stock light_3: the whole ring breathes 0 -> (108,162,153) -> 0 in 18 steps of 100 ms */
	int s = (int)(t / 0.1) % 18, k = s < 9 ? s + 1 : 17 - s;
	fill(f, (struct rgb){ 12 * k, 18 * k, 17 * k });
}

static void fx_execute(struct rgb *f, double t, int pos)
{
	/* A single two-LED arc chases clockwise around the blue ring twice as fast
	 * as the thinking pattern. */
	fill(f, BASE);
	int s = (int)(t / 0.01) * 2 + (pos < 0 ? 0 : pos);
	f[wrap(s)] = HIGH;
	f[wrap(s + 1)] = HIGH;
}

static void fx_confirm(struct rgb *f, double t)
{
	/* Slow amber pulse: wait for the user or trusted approver. */
	int phase = (int)(t / 0.25) % 2;
	fill(f, phase ? AMBER : scale(AMBER, 0.25));
}

static void fx_error(struct rgb *f, double t)
{
	/* Two quick red flashes per second. */
	int slot = (int)(t / 0.125) % 8;
	int on = slot == 0 || slot == 1 || slot == 4 || slot == 5;
	fill(f, on ? RED : OFF);
}

static void fx_mute(struct rgb *f, double t)
{
	/* stock light_07: LEDs 17,0,1 and 8,9,10 ramp to red in 10 steps of 50 ms, the rest off */
	static const int arc[6] = { 17, 0, 1, 8, 9, 10 };
	int k = t >= 0.5 ? 10 : (int)(t / 0.05) + 1;
	fill(f, OFF);
	for (int i = 0; i < 6; i++) f[arc[i]] = (struct rgb){ 20 * k, 0, 2 * k };
}

static void fx_setup(struct rgb *f, double t)
{
	/* stock light_06: orange (55,10,0) brightening in 4 steps of 100 ms to (255,30,0) */
	int k = t >= 0.4 ? 4 : (int)(t / 0.1);
	fill(f, (struct rgb){ 55 + 50 * k, 10 + 5 * k, 0 });
}

static void fx_boot(struct rgb *f, double t)
{
	/* a dim blue comet, one turn in 1.8 s; no stock counterpart (its ring stays dark until the sound) */
	double head = fmod(t / 0.1, N);
	for (int i = 0; i < N; i++) {
		double d = fmod(head - i + N, N);	/* LEDs behind the head */
		f[i] = scale(BASE, d < 8 ? 1 - d / 8 : 0);
	}
}

static void fx_volume(struct rgb *f, int v)
{
	/* level bar clockwise from the top on the blue ring */
	int n = (v * N + 50) / 100;
	if (v > 0 && n == 0) n = 1;
	fill(f, BASE);
	for (int i = 0; i < n; i++) f[i] = HIGH;
}

static int capturing(void)
{
	return st.voice == V_WAKE || st.voice == V_LISTEN;
}

static void render(struct rgb *f, double t)
{
	if (capturing() && t - st.voice_t >= CAPTURE_LIMIT) st.voice = V_IDLE;
	if (st.boot && t - st.boot_t >= BOOT_LIMIT) st.boot = 0;
	if (st.setup) { fx_setup(f, t - st.setup_t); return; }
	if (st.mute) { fx_mute(f, t - st.mute_t); return; }
	if (st.volume_t && t - st.volume_t < 1.5) { fx_volume(f, st.volume); return; }
	double vt = t - st.voice_t;
	switch (st.voice) {
	case V_WAKE: case V_LISTEN: fx_wake(f, vt, st.pos); break;
	case V_THINK: fx_think(f, vt, st.pos); break;
	case V_SPEAK: fx_speak(f, vt); break;
	case V_EXECUTE: fx_execute(f, vt, st.pos); break;
	case V_CONFIRM: fx_confirm(f, vt); break;
	case V_ERROR: fx_error(f, vt); break;
	default:
		if (st.boot == 1) fx_boot(f, t - st.boot_t);
		else if (st.boot) fx_speak(f, t - st.boot_t);
		else fill(f, OFF);
		break;
	}
}

static void output(const struct rgb *f)
{
	for (int i = 0; i < N; i++) {
		struct rgb c = st.night ? scale(f[i], 0.15) : f[i];
		int v[3] = { c.r > 255 ? 255 : c.r, c.g > 255 ? 255 : c.g, c.b > 255 ? 255 : c.b };
		for (int k = 0; k < 3; k++) {
			if (v[k] == cur[i][k] || fds[i][k] < 0) continue;
			char b[8];
			int n = snprintf(b, sizeof b, "%d", v[k]);
			if (pwrite(fds[i][k], b, (size_t)n, 0) == n) cur[i][k] = v[k];
		}
	}
}

static int animating(double t)
{
	if (st.setup) return t - st.setup_t < 0.5;
	if (st.mute) return t - st.mute_t < 0.6;
	if (st.volume_t && t - st.volume_t < 1.6) return 1;
	return (st.voice == V_IDLE && st.boot) || st.voice == V_THINK || st.voice == V_SPEAK || st.voice == V_EXECUTE ||
	       st.voice == V_CONFIRM || st.voice == V_ERROR ||
	       ((st.voice == V_WAKE || st.voice == V_LISTEN) && t - st.voice_t < 0.6);
}

/* A static direction arc still needs a deadline if an event or the assistant is lost. */
static int poll_timeout(double t)
{
	if (animating(t)) return FRAME_MS;
	if (!capturing()) return -1;
	double left = CAPTURE_LIMIT - (t - st.voice_t);
	return left > 0 ? (int)ceil(left * 1000) : 0;
}

static void command(char *line)
{
	char *arg = strchr(line, ' ');
	if (arg) *arg++ = 0;
	double t = now();
	int v = arg ? atoi(arg) : 0;
	if (verbose) fprintf(stderr, "led: %s %s\n", line, arg ? arg : "");
	if (!strcmp(line, "wake")) {
		st.pos = arg && v >= 0 ? wrap(st.offset + (st.ccw ? -1 : 1) * ((v + 10) / 20)) : -1;
		st.voice = V_WAKE;
		st.voice_t = t;
	} else if (!strcmp(line, "capture-end")) {
		/* The assistant may already have advanced to thinking or speaking. */
		if (capturing()) st.voice = V_IDLE;
	} else if (!strcmp(line, "state") && arg) {
		enum voice nv = !strcmp(arg, "listening") ? V_LISTEN : !strcmp(arg, "thinking") ? V_THINK :
				!strcmp(arg, "speaking") ? V_SPEAK : !strcmp(arg, "executing") ? V_EXECUTE :
				!strcmp(arg, "confirm") ? V_CONFIRM : !strcmp(arg, "error") ? V_ERROR : V_IDLE;
		/* listening right after a wake keeps the wake picture (the stock ring does not change either) */
		if (nv == V_LISTEN && (st.voice == V_WAKE || st.voice == V_LISTEN)) return;
		if (nv != st.voice) st.voice_t = t;
		st.voice = nv;
	} else if (!strcmp(line, "mute")) {
		if (!!v != st.mute) st.mute_t = t;
		st.mute = !!v;
	} else if (!strcmp(line, "volume")) {
		st.volume = v < 0 ? 0 : v > 100 ? 100 : v;
		st.volume_t = t;
	} else if (!strcmp(line, "setup")) {
		if (!!v != st.setup) st.setup_t = t;
		st.setup = !!v;
	} else if (!strcmp(line, "boot")) {
		st.boot = v;
		st.boot_t = t;
	} else if (!strcmp(line, "night")) {
		st.night = !!v;
	}
}

static int client(const char *path, int argc, char **argv)
{
	char msg[128] = "";
	for (int i = 0; i < argc; i++) {
		if (i) strncat(msg, " ", sizeof msg - strlen(msg) - 1);
		strncat(msg, argv[i], sizeof msg - strlen(msg) - 1);
	}
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (fd < 0 || sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&a, sizeof a) < 0) return 1;
	return 0;
}


int main(int argc, char **argv)
{
	const char *path = "/run/lx06/led.sock";
	int o, daemon = 0, use_syslog = 0;
	while ((o = getopt(argc, argv, "+da:cCs:vL")) != -1) {
		switch (o) {
		case 'd': daemon = 1; break;
		case 'a': st.offset = atoi(optarg); break;
		case 'c': st.ccw = 1; break;
		case 'C': st.ccw = 0; break;
		case 's': path = optarg; break;
		case 'v': verbose = 1; break;
		case 'L': use_syslog = 1; break;
		default:
			fprintf(stderr, "usage: lx06-led -d [-a offset] [-c|-C] [-s socket] [-v] [-L] | lx06-led <command...>\n");
			return 2;
		}
	}
	if (!daemon) return optind < argc ? client(path, argc - optind, argv + optind) : 2;
	if (use_syslog) {
		FILE *lg = popen("exec logger -t lx06-led", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	static const char *col[3] = { "red", "green", "blue" };
	for (int i = 0; i < N; i++)
		for (int k = 0; k < 3; k++) {
			char p[64];
			snprintf(p, sizeof p, "/sys/class/leds/%s:ring-%d/brightness", col[k], i);
			fds[i][k] = open(p, O_WRONLY | O_CLOEXEC);
			cur[i][k] = -1;
		}
	if (fds[0][0] < 0) fprintf(stderr, "led: no LED ring\n");

	mkdir("/run/lx06", 0755);
	unlink(path);
	int sfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (sfd < 0 || bind(sfd, (struct sockaddr *)&a, sizeof a)) { perror(path); return 1; }
	chmod(path, 0660);
	fprintf(stderr, "led: ready on %s, angle 0 at LED %d, %sclockwise\n", path, st.offset, st.ccw ? "counter-" : "");

	struct rgb f[N];
	render(f, now());
	output(f);
	while (!quit) {
		double t = now();
		struct pollfd p = { .fd = sfd, .events = POLLIN };
		int r = poll(&p, 1, poll_timeout(t));
		if (r < 0 && errno != EINTR) break;
		if (r > 0 && p.revents) {
			char buf[128];
			ssize_t n;
			while ((n = recv(sfd, buf, sizeof buf - 1, MSG_DONTWAIT)) > 0) {
				buf[n] = 0;
				buf[strcspn(buf, "\n")] = 0;
				command(buf);
			}
		}
		render(f, now());
		output(f);
	}
	fill(f, OFF);
	st.night = 0;
	output(f);
	unlink(path);
	return 0;
}
