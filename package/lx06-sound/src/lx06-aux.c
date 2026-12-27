/*
 * lx06-aux: aux-in jack passthrough. While a plug is in (SW_LINEIN_INSERT, gpio-keys "aux-in"), the jack's ADC
 * (hw:0,3, TDM-B) is captured and fed to lx06-sound as a live "aux" source: above media, ducked by voice and
 * alarms, on the master volume; the server's drift control absorbs the ADC/DAC clock difference. Unplugging
 * stops it at once (the stock linein did the same: record the jack, play it back).
 *
 *   lx06-aux [-D pcm] [-s socket] [-v] [-L]
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define RATE 48000
#define CH 2
#define PERIOD (RATE / 100)	/* 10 ms per packet */

static int verbose;
static pid_t prompt_pid;
static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

/* Prompt playback must not block capture or the next jack edge. There is at
 * most one child, so a quick unplug cancels an obsolete insertion prompt. */
static void stop_prompt(void)
{
	if (prompt_pid <= 0) return;
	kill(prompt_pid, SIGTERM);
	while (waitpid(prompt_pid, NULL, 0) < 0 && errno == EINTR) {}
	prompt_pid = 0;
}

static void jack_prompt(const char *socket, const char *file)
{
	stop_prompt();
	if (access(file, R_OK)) return;
	/* spawn resets caught signal handlers atomically, including when a jack
	 * edge arrives before the player has reached exec. */
	extern char **environ;
	char *args[] = { "lx06-play", "-s", (char *)socket, "-c", "voice", (char *)file, NULL };
	if (posix_spawnp(&prompt_pid, args[0], NULL, NULL, args, environ)) prompt_pid = 0;
}

#define BIT(a, n) ((a)[(n) / 8] >> ((n) % 8) & 1)

/* the input device that reports SW_LINEIN_INSERT; *in = current switch state */
static int open_jack(int *in)
{
	const char *override = getenv("LX06_AUX_JACK");
	if (override) {
		int fd = open(override, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd >= 0) *in = 0;
		return fd;
	}
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int fd = -1;
	while (d && (e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5)) continue;
		char p[300];
		snprintf(p, sizeof p, "/dev/input/%s", e->d_name);
		int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		uint8_t sw[(SW_MAX + 8) / 8] = { 0 };
		if (f >= 0 && ioctl(f, EVIOCGBIT(EV_SW, sizeof sw), sw) >= 0 && BIT(sw, SW_LINEIN_INSERT)) {
			memset(sw, 0, sizeof sw);
			ioctl(f, EVIOCGSW(sizeof sw), sw);
			*in = BIT(sw, SW_LINEIN_INSERT);
			fd = f;
			break;
		}
		if (f >= 0) close(f);
	}
	if (d) closedir(d);
	return fd;
}

/* drains switch events; returns the new state, or the old one if nothing changed */
static int jack_state(int fd, int cur)
{
	struct input_event ev;
	while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev)
		if (ev.type == EV_SW && ev.code == SW_LINEIN_INSERT) cur = ev.value != 0;
	return cur;
}

static int connect_sound(const char *path)
{
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) { if (fd >= 0) close(fd); return -1; }
	static const char h[] = "H{\"class\":\"aux\",\"name\":\"aux-in\",\"live\":true}";
	uint8_t f[6] = { 'F' };
	uint32_t r = RATE;
	memcpy(f + 1, &r, 4);
	f[5] = CH;
	if (send(fd, h, sizeof h - 1, MSG_NOSIGNAL) < 0 || send(fd, f, sizeof f, MSG_NOSIGNAL) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static snd_pcm_t *open_capture(const char *dev)
{
	snd_pcm_t *pcm;
	int err;
	if ((err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, 0)) < 0) {
		fprintf(stderr, "aux: %s: %s\n", dev, snd_strerror(err));
		return NULL;
	}
	if ((err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, CH, RATE, 1,
				      40000)) < 0) {
		fprintf(stderr, "aux: %s: %s\n", dev, snd_strerror(err));
		snd_pcm_close(pcm);
		return NULL;
	}
	/* start explicitly: readi's implicit start does not happen through plughw here (the wait then fails with
	 * EIO in PREPARED) */
	snd_pcm_start(pcm);
	return pcm;
}

int main(int argc, char **argv)
{
	const char *dev = "plughw:0,3", *path = "/run/lx06/sound.sock";
	int o, use_syslog = 0;
	while ((o = getopt(argc, argv, "D:s:vL")) != -1) {
		switch (o) {
		case 'D': dev = optarg; break;
		case 's': path = optarg; break;
		case 'v': verbose = 1; break;
		case 'L': use_syslog = 1; break;
		default:
			fprintf(stderr, "usage: lx06-aux [-D pcm] [-s socket] [-v] [-L]\n");
			return 2;
		}
	}
	if (use_syslog) {
		FILE *lg = popen("exec logger -t lx06-aux", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	signal(SIGPIPE, SIG_IGN);

	int in = 0, jfd = open_jack(&in);
	if (jfd < 0) { fprintf(stderr, "aux: no aux-in switch (SW_LINEIN_INSERT)\n"); return 1; }
	fprintf(stderr, "aux: ready, jack %s\n", in ? "in" : "out");

	snd_pcm_t *pcm = NULL;
	int sfd = -1;
	static int16_t buf[PERIOD * CH];
	static uint8_t pkt[1 + sizeof buf];
	while (!quit) {
		if (prompt_pid > 0 && waitpid(prompt_pid, NULL, WNOHANG) == prompt_pid) prompt_pid = 0;
		int was_in = in;
		in = jack_state(jfd, in);
		if (in != was_in) jack_prompt(path, in ? "/data/lx06/sound/aux_on.opus" : "/data/lx06/sound/aux_off.opus");
		if (!in) {
			if (pcm || sfd >= 0) fprintf(stderr, "aux: unplugged\n");
			if (pcm) { snd_pcm_close(pcm); pcm = NULL; }
			if (sfd >= 0) { close(sfd); sfd = -1; }
			struct pollfd p = { .fd = jfd, .events = POLLIN };
			poll(&p, 1, 1000);
			continue;
		}
		if (sfd < 0 && (sfd = connect_sound(path)) < 0) { sleep(1); continue; }
		if (!pcm) {
			if (!(pcm = open_capture(dev))) { close(sfd); sfd = -1; sleep(1); continue; }
			fprintf(stderr, "aux: plugged in, playing %s\n", dev);
		}
		snd_pcm_sframes_t n = snd_pcm_readi(pcm, buf, PERIOD);
		if (n < 0) {
			if (verbose) fprintf(stderr, "aux: capture %s (%ld, state %s)\n", snd_strerror((int)n), (long)n, snd_pcm_state_name(snd_pcm_state(pcm)));
			if (snd_pcm_recover(pcm, (int)n, 1) < 0) { snd_pcm_close(pcm); pcm = NULL; }
			else snd_pcm_start(pcm);
			continue;
		}
		pkt[0] = 'P';
		memcpy(pkt + 1, buf, (size_t)n * CH * 2);
		if (send(sfd, pkt, 1 + (size_t)n * CH * 2, MSG_NOSIGNAL) < 0) {
			fprintf(stderr, "aux: lost lx06-sound\n");
			close(sfd);
			sfd = -1;
			snd_pcm_close(pcm);	/* restart cleanly: no stale capture buffered against the new source */
			pcm = NULL;
		}
	}
	if (pcm) snd_pcm_close(pcm);
	if (sfd >= 0) close(sfd);
	close(jfd);
	stop_prompt();
	return 0;
}
