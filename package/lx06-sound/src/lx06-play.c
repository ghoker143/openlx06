/*
 * lx06-play: play a WAV file, an Ogg Opus file (the stock prompts) or raw s16le PCM through lx06-sound and
 * wait until it has been heard.
 *
 *   lx06-play [-c voice|alarm|aux|media] [-l] [-k ppm] [-r rate] [-n channels] [-s socket] [file|-]
 *
 * WAV (PCM 16-bit) headers set rate/channels; otherwise -r/-n (default 48000/2). SIGINT/SIGTERM stops at once.
 * -l marks a live source on its own clock (e.g. `arecord ... | lx06-play -l -c aux -`); -k paces the input by
 * this process's clock skewed by ppm (testing the server's drift compensation with a file).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "oggopus.h"

static int fd = -1;
static struct oggopus opus;	/* played instead of the input */
static int is_opus;

static void on_sig(int sig)
{
	(void)sig;
	char c = 'S';
	if (fd >= 0) send(fd, &c, 1, MSG_NOSIGNAL);
	_exit(130);
}

static ssize_t readn(int in, void *buf, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(in, (char *)buf + got, n - got);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		got += (size_t)r;
	}
	return (ssize_t)got;
}

static ssize_t src_read(int in, void *buf, size_t n)
{
	static int16_t pcm[OGGOPUS_FRAMES * 2];
	static size_t pos, len;
	size_t got = 0;
	if (!is_opus) return readn(in, buf, n);
	while (got < n) {
		if (pos == len) {
			pos = 0;
			len = (size_t)oggopus_read(&opus, pcm) * 2 * (size_t)opus.channels;
			if (!len) break;
		}
		size_t k = len - pos < n - got ? len - pos : n - got;
		memcpy((char *)buf + got, (char *)pcm + pos, k);
		pos += k;
		got += k;
	}
	return (ssize_t)got;
}

/* the rest of in after the first 12 bytes (in hdr) */
static int opus_in(int in, const uint8_t *hdr, uint32_t *rate, int *ch)
{
	size_t cap = 1 << 16, n = 12;
	uint8_t *d = malloc(cap);
	if (!d) return -1;
	memcpy(d, hdr, 12);
	for (ssize_t r; (r = readn(in, d + n, cap - n)) > 0;) {
		n += (size_t)r;
		if (n == cap) {
			uint8_t *q = cap < (64u << 20) ? realloc(d, cap * 2) : NULL;
			if (!q) { free(d); return -1; }
			d = q;
			cap *= 2;
		}
	}
	if (oggopus_open(&opus, d, n)) return -1;
	is_opus = 1;
	*rate = 48000;
	*ch = opus.channels;
	return 0;
}

/* reads a RIFF header from in (first 12 bytes already in hdr); leaves in at the start of the data */
static int wav(int in, const uint8_t *hdr, uint32_t *rate, int *ch)
{
	if (memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) return -1;
	uint8_t c[8];
	while (readn(in, c, 8) == 8) {
		uint32_t len = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
		if (!memcmp(c, "data", 4)) return 0;
		uint8_t f[64];
		uint32_t k = len < sizeof f ? len : sizeof f;
		if (readn(in, f, k) != (ssize_t)k) return -1;
		if (!memcmp(c, "fmt ", 4) && k >= 16) {
			if ((f[0] | f[1] << 8) != 1 || (f[14] | f[15] << 8) != 16) {
				fprintf(stderr, "lx06-play: only 16-bit PCM WAV\n");
				return -1;
			}
			*ch = f[2] | f[3] << 8;
			*rate = f[4] | f[5] << 8 | f[6] << 16 | (uint32_t)f[7] << 24;
		}
		for (uint32_t skip = len - k + (len & 1); skip; skip--)
			if (readn(in, f, 1) != 1) return -1;
	}
	return -1;
}

int main(int argc, char **argv)
{
	const char *cls = "media", *path = "/run/lx06/sound.sock";
	uint32_t rate = 48000;
	int ch = 2, o, live = 0, pace = 0;
	double ppm = 0;
	while ((o = getopt(argc, argv, "c:lk:r:n:s:")) != -1) {
		switch (o) {
		case 'c': cls = optarg; break;
		case 'l': live = 1; break;
		case 'k': pace = 1; ppm = atof(optarg); break;
		case 'r': rate = (uint32_t)atoi(optarg); break;
		case 'n': ch = atoi(optarg); break;
		case 's': path = optarg; break;
		default:
			fprintf(stderr, "usage: lx06-play [-c voice|alarm|aux|media] [-l] [-k ppm] [-r rate] [-n ch] [-s socket] [file|-]\n");
			return 2;
		}
	}
	int in = 0;
	if (optind < argc && strcmp(argv[optind], "-") && (in = open(argv[optind], O_RDONLY | O_CLOEXEC)) < 0) {
		perror(argv[optind]);
		return 1;
	}
	static uint8_t pkt[1 + 65536];
	size_t pre = 0;
	ssize_t r = readn(in, pkt + 1, 12);
	if (r == 12 && !memcmp(pkt + 1, "RIFF", 4)) {
		if (wav(in, pkt + 1, &rate, &ch) < 0) { fprintf(stderr, "lx06-play: bad WAV\n"); return 1; }
	} else if (r == 12 && !memcmp(pkt + 1, "OggS", 4)) {
		if (opus_in(in, pkt + 1, &rate, &ch) < 0) { fprintf(stderr, "lx06-play: bad Ogg Opus\n"); return 1; }
	} else if (r > 0) {
		pre = (size_t)r;
	}
	if (ch < 1 || ch > 8 || rate < 4000) { fprintf(stderr, "lx06-play: bad format\n"); return 1; }

	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) { perror(path); return 1; }
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	char h[96];
	int hl = snprintf(h, sizeof h, "H{\"class\":\"%s\",\"name\":\"lx06-play\",\"live\":%s}", cls,
			  live ? "true" : "false");
	uint8_t f[6] = { 'F' };
	memcpy(f + 1, &rate, 4);
	f[5] = (uint8_t)ch;
	if (send(fd, h, (size_t)hl, 0) < 0 || send(fd, f, sizeof f, 0) < 0) { perror("send"); return 1; }

	/* 50 ms per packet (the server accepts up to 100 ms); 10 ms when pacing */
	size_t frame = 2 * (size_t)ch, chunk = rate / (pace ? 100 : 20) * frame;
	struct timespec next;
	clock_gettime(CLOCK_MONOTONIC, &next);
	long step = (long)(10e6 / (1.0 + ppm / 1e6));	/* ns per 10 ms of audio at the skewed clock */
	if (chunk > sizeof pkt - 1) chunk = (sizeof pkt - 1) / frame * frame;
	pkt[0] = 'P';
	for (;;) {
		r = src_read(in, pkt + 1 + pre, chunk - pre);
		size_t len = pre + (r > 0 ? (size_t)r : 0);
		pre = 0;
		len -= len % frame;
		if (pace) {
			next.tv_nsec += step;
			while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
			clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
		}
		if (len && send(fd, pkt, 1 + len, 0) < 0) { perror("send"); return 1; }
		if (r <= 0 || len < chunk) break;
	}
	char e = 'E', d[8];
	if (send(fd, &e, 1, 0) < 0) return 1;
	while ((r = recv(fd, d, sizeof d, 0)) > 0 && d[0] != 'D');
	return r > 0 ? 0 : 1;
}
