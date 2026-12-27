#define _GNU_SOURCE
#include "play.h"
#include <errno.h>
#include <fcntl.h>
#include <mpg123.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* A client of lx06-sound (package/lx06-sound), which owns the speaker PCM, keeps it running (the TAS5805M
 * reloads its DSP for ~0.3 s whenever playback starts) and converts every stream to its fixed format. Here a
 * thread sends the queued PCM over the socket (the server's backpressure blocks only this thread) and turns
 * the server's "played out" reply into the player_fd notification. */

struct chunk {
	struct chunk *next;
	unsigned gen;
	int rate, ch;
	size_t frames;
	int16_t pcm[];
};

struct player {
	char *path, *cls;
	pthread_t th;
	pthread_mutex_t mu;
	struct chunk *head, *tail;
	unsigned gen;		/* bumped by player_stop: older chunks are dropped */
	unsigned sent_gen;	/* generation of the current connection (a stop reconnects) */
	int ending, active, paused, quit, failed;
	int paused_sent;
	uint32_t end_id;	/* id of the 'E' sent for the current stream, 0 = none yet */
	uint32_t next_id;
	int pipe[2];		/* to the caller: a stream finished */
	int wake[2];		/* to the thread: state changed */
	mpg123_handle *mh;
	int mp3_open, mp3_rate, mp3_ch;
	size_t mp3_frames;
};

static void notify(struct player *p)
{
	char c = 1;
	if (write(p->pipe[1], &c, 1) < 0) { /* pipe full: already signalled */ }
}

static void kick(struct player *p)
{
	char c = 1;
	if (write(p->wake[1], &c, 1) < 0) { /* already pending */ }
}

static int connect_server(struct player *p)
{
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", p->path);
	if (fd < 0) return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	char h[128];
	int n = snprintf(h, sizeof h, "H{\"class\":\"%s\",\"name\":\"assistant\"}", p->cls);
	if (send(fd, h, (size_t)n, MSG_NOSIGNAL) < 0) { close(fd); return -1; }
	return fd;
}

static void clear_queue(struct player *p)
{
	while (p->head) { struct chunk *c = p->head; p->head = c->next; free(c); }
	p->tail = NULL;
}

/* with p->mu held: the server is gone, nothing can play; report a finishing stream as done */
static void lost_locked(struct player *p)
{
	int was_active = p->active;
	clear_queue(p);
	p->end_id = 0;
	if (was_active) p->failed = 1;
	p->ending = 0;
	p->active = 0;
	if (was_active) notify(p);
}

static int send_ctl(int fd, char t, uint32_t id)
{
	uint8_t b[5] = { (uint8_t)t };
	memcpy(b + 1, &id, 4);
	return send(fd, b, sizeof b, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

static void *thread(void *arg)
{
	struct player *p = arg;
	static uint8_t pkt[1 + 4800 * 2 * 2];	/* up to 100 ms of 48 kHz stereo; the server takes <= 100 ms */
	int fd = -1, cur_rate = 0, cur_ch = 0;
	struct chunk *c = NULL;			/* chunk being sent */
	size_t off = 0;

	pthread_mutex_lock(&p->mu);
	while (!p->quit) {
		if (fd < 0) {
			pthread_mutex_unlock(&p->mu);
			fd = connect_server(p);
			pthread_mutex_lock(&p->mu);
			if (fd < 0) {
				lost_locked(p);
				if (c) { free(c); c = NULL; }
				pthread_mutex_unlock(&p->mu);
				struct pollfd w = { .fd = p->wake[0], .events = POLLIN };
				poll(&w, 1, 1000);
				char b[16];
				while (read(p->wake[0], b, sizeof b) > 0);
				pthread_mutex_lock(&p->mu);
				continue;
			}
			cur_rate = cur_ch = 0;
			p->sent_gen = p->gen;
			p->paused_sent = 0;
		}
		int bad = 0;
		/* stop (generation change): hang up. Audio still in the socket buffers would otherwise play before
		 * an 'S' got through; the server drops a closed source with everything it queued at once. */
		if (p->sent_gen != p->gen) {
			if (c) { free(c); c = NULL; }
			p->end_id = 0;
			close(fd);
			fd = -1;
			continue;
		}
		if (p->paused != p->paused_sent) {
			p->paused_sent = p->paused;
			bad |= send_ctl(fd, p->paused ? 'Z' : 'R', 0);
		}
		if (!c && p->head) {
			c = p->head;
			p->head = c->next;
			if (!p->head) p->tail = NULL;
			off = 0;
			if (c->gen != p->gen) { free(c); c = NULL; continue; }
		}
		if (!c && !p->head && p->ending && !p->end_id) {
			p->end_id = ++p->next_id ? p->next_id : ++p->next_id;
			bad |= send_ctl(fd, 'E', p->end_id);
		}
		short ev = POLLIN;
		if (c) ev |= POLLOUT;
		pthread_mutex_unlock(&p->mu);

		struct pollfd pf[2] = { { .fd = fd, .events = ev }, { .fd = p->wake[0], .events = POLLIN } };
		if (!bad && poll(pf, 2, -1) < 0 && errno != EINTR) bad = 1;
		if (pf[1].revents) { char b[16]; while (read(p->wake[0], b, sizeof b) > 0); }
		if (!bad && (pf[0].revents & POLLOUT) && c) {
			if (c->rate != cur_rate || c->ch != cur_ch) {
				uint8_t f[6] = { 'F' };
				uint32_t r = (uint32_t)c->rate;
				memcpy(f + 1, &r, 4);
				f[5] = (uint8_t)c->ch;
				if (send(fd, f, sizeof f, MSG_NOSIGNAL) < 0) bad = 1;
				cur_rate = c->rate;
				cur_ch = c->ch;
			}
			size_t max = (size_t)c->rate / 10, n = c->frames - off < max ? c->frames - off : max;
			size_t bytes = n * (size_t)c->ch * 2;
			if (bytes > sizeof pkt - 1) { n = (sizeof pkt - 1) / (2 * (size_t)c->ch); bytes = n * (size_t)c->ch * 2; }
			pkt[0] = 'P';
			memcpy(pkt + 1, c->pcm + off * (size_t)c->ch, bytes);
			if (!bad && send(fd, pkt, 1 + bytes, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
				if (errno != EAGAIN) bad = 1;
			} else if (!bad) {
				off += n;
			}
		}
		pthread_mutex_lock(&p->mu);
		if (c && off >= c->frames) { free(c); c = NULL; }
		if (!bad && (pf[0].revents & POLLIN)) {
			uint8_t d[8];
			ssize_t r = recv(fd, d, sizeof d, MSG_DONTWAIT);
			if (r == 0 || (r < 0 && errno != EAGAIN)) bad = 1;
			else if (r >= 5 && d[0] == 'D') {
				uint32_t id;
				memcpy(&id, d + 1, 4);
				if (id && id == p->end_id && p->ending) {
					p->end_id = 0;
					p->ending = 0;
					p->active = 0;
					notify(p);
				}
			}
		}
		if (bad || (pf[0].revents & (POLLHUP | POLLERR))) {
			fprintf(stderr, "play: lost lx06-sound\n");
			close(fd);
			fd = -1;
			if (c) { free(c); c = NULL; }
			lost_locked(p);
		}
	}
	pthread_mutex_unlock(&p->mu);
	if (c) free(c);
	if (fd >= 0) close(fd);
	return NULL;
}

struct player *player_new(const char *path, const char *cls)
{
	struct player *p = calloc(1, sizeof *p);
	if (!p) return NULL;
	p->path = strdup(path);
	p->cls = strdup(cls);
	pthread_mutex_init(&p->mu, NULL);
	if (pipe2(p->pipe, O_CLOEXEC | O_NONBLOCK) || pipe2(p->wake, O_CLOEXEC | O_NONBLOCK)) { free(p); return NULL; }
#if MPG123_API_VERSION < 46
	mpg123_init();
#endif
	p->mh = mpg123_new(NULL, NULL);
	if (p->mh) {
		mpg123_param(p->mh, MPG123_FLAGS, MPG123_QUIET, 0);
		mpg123_format_none(p->mh);
		static const long rates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
		for (size_t i = 0; i < sizeof rates / sizeof *rates; i++)
			mpg123_format(p->mh, rates[i], MPG123_MONO | MPG123_STEREO, MPG123_ENC_SIGNED_16);
	}
	pthread_create(&p->th, NULL, thread, p);
	return p;
}

void player_free(struct player *p)
{
	if (!p) return;
	pthread_mutex_lock(&p->mu);
	p->quit = 1;
	p->gen++;
	clear_queue(p);
	pthread_mutex_unlock(&p->mu);
	kick(p);
	pthread_join(p->th, NULL);
	if (p->mh) mpg123_delete(p->mh);
	close(p->pipe[0]);
	close(p->pipe[1]);
	close(p->wake[0]);
	close(p->wake[1]);
	free(p->path);
	free(p->cls);
	free(p);
}

void player_pcm(struct player *p, int rate, int channels, const int16_t *pcm, size_t frames)
{
	if (!frames || rate < 4000 || channels <= 0 || channels > 8) return;
	struct chunk *c = malloc(sizeof *c + frames * channels * sizeof *pcm);
	if (!c) return;
	c->next = NULL;
	c->rate = rate;
	c->ch = channels;
	c->frames = frames;
	memcpy(c->pcm, pcm, frames * channels * sizeof *pcm);
	pthread_mutex_lock(&p->mu);
	c->gen = p->gen;
	if (!p->active && !p->ending) p->failed = 0;
	if (p->tail) p->tail->next = c; else p->head = c;
	p->tail = c;
	p->active = 1;
	pthread_mutex_unlock(&p->mu);
	kick(p);
}

int player_mp3(struct player *p, const void *data, size_t len)
{
	if (!p->mh) return -1;
	if (!p->mp3_open) {
		if (mpg123_open_feed(p->mh) != MPG123_OK) return -1;
		p->mp3_open = 1;
		p->mp3_rate = p->mp3_ch = 0;
		p->mp3_frames = 0;
	}
	if (mpg123_feed(p->mh, data, len) != MPG123_OK) return -1;
	static int16_t out[8192];
	for (;;) {
		size_t got = 0;
		int r = mpg123_read(p->mh, out, sizeof out, &got);
		/* A reused decoder may keep its previous format across close/open_feed.
		 * In that case the next reply starts with PCM, without NEW_FORMAT. */
		if (r == MPG123_NEW_FORMAT || (got && !p->mp3_rate)) {
			long rate;
			int ch, enc;
			if (mpg123_getformat(p->mh, &rate, &ch, &enc) != MPG123_OK || rate <= 0 ||
			    ch < 1 || ch > 2 || enc != MPG123_ENC_SIGNED_16) {
				fprintf(stderr, "play: invalid MP3 output format\n");
				p->mp3_rate = 0;
				return -1;
			}
			p->mp3_rate = (int)rate;
			p->mp3_ch = ch;
		}
		if (got) {
			size_t frames = got / (2 * p->mp3_ch);
			player_pcm(p, p->mp3_rate, p->mp3_ch, out, frames);
			p->mp3_frames += frames;
		}
		if (r == MPG123_NEED_MORE) return 0;
		if (r == MPG123_DONE) return 0;
		if (r != MPG123_OK && r != MPG123_NEW_FORMAT) return -1;
	}
}

void player_end(struct player *p)
{
	if (p->mp3_open) {
		fprintf(stderr, "play: MP3 decoded %zu frames at %d Hz x%d\n", p->mp3_frames, p->mp3_rate, p->mp3_ch);
		mpg123_close(p->mh);
		p->mp3_open = 0;
	}
	pthread_mutex_lock(&p->mu);
	if (p->active) { p->ending = 1; p->end_id = 0; } else notify(p);
	pthread_mutex_unlock(&p->mu);
	kick(p);
}

void player_stop(struct player *p)
{
	if (p->mp3_open) { mpg123_close(p->mh); p->mp3_open = 0; }
	pthread_mutex_lock(&p->mu);
	p->gen++;
	clear_queue(p);
	p->ending = 0;
	p->active = 0;
	p->paused = 0;
	p->failed = 0;
	p->end_id = 0;
	pthread_mutex_unlock(&p->mu);
	kick(p);
}

int player_failed(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	int failed = p->failed;
	pthread_mutex_unlock(&p->mu);
	return failed;
}

void player_clear_failed(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	p->failed = 0;
	pthread_mutex_unlock(&p->mu);
}

int player_pause(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	int r = p->active && !p->paused ? 0 : -1;
	if (!r) p->paused = 1;
	pthread_mutex_unlock(&p->mu);
	kick(p);
	return r;
}

int player_resume(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	int r = p->active && p->paused ? 0 : -1;
	if (!r) p->paused = 0;
	pthread_mutex_unlock(&p->mu);
	kick(p);
	return r;
}

int player_paused(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	int v = p->paused;
	pthread_mutex_unlock(&p->mu);
	return v;
}

int player_busy(struct player *p)
{
	pthread_mutex_lock(&p->mu);
	int b = p->active;
	pthread_mutex_unlock(&p->mu);
	return b;
}

int player_fd(struct player *p) { return p->pipe[0]; }

void player_ack(struct player *p)
{
	char buf[16];
	while (read(p->pipe[0], buf, sizeof buf) > 0);
}
