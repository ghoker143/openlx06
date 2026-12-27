/* lx06-nearest: of several Xiaomi speakers that hear the wake word, only the one closest to the talker answers.
 *
 * Stock speakers settle this among themselves on the LAN (libmdspeech over libiotdcm). No cloud and no credentials
 * are involved in the part used here ("V0"):
 *   heartbeat  UDP multicast 239.255.255.123:10010 every 5 s, 23 bytes:
 *              C0 | version | 0 | u32le sum of the following 16 bytes (counting itself as 0) | 8 bytes | IPv4 | u16le port
 *   link       ENet 1.3 to that address and port, two channels, reliable packets on channel 0
 *   message    "mdspeech_protobuf_message" padded to 160 bytes | u32le length | protobuf
 *                network_protocol { 1 header { 1 "mispeech_x"  2 version  3 type  4 sum of the content's bytes }  2 content }
 *   types      3 query: who are you    4 device_info    6 device_info after a mute change
 *              1 wakeup_info: heard it, with its voice power    5 notification: I answer    0x40 ack
 * Every speaker that wakes sends its power to the others and waits up to 0.3 s for theirs; the highest answers.
 * A new link is asked for its device_info. Group and user id only have to match, and the peer tells its own when
 * asked, so it gets them back.
 *
 * lx06-audiod asks on its event socket ("heard power=") and we answer "win" or "lose"; "arbiter on" is only set while
 * there is a speaker to compare with, so alone nothing waits.
 *
 * Wi-Fi power save delays what others send us by 0.1 to 0.3 s, too long for this. It is switched off when the wake
 * word is heard, which makes the access point deliver at once what it held back, and on again after the
 * conversation. A child process that stays root does only that; the rest runs as the user given with -u.
 *
 * Not done: we send no heartbeat, so two speakers running this do not find each other.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <enet/enet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "powersave.h"

#define GROUP "239.255.255.123"
#define GROUP_PORT 10010
#define HB_LEN 23
#define NAME "mdspeech_protobuf_message"
#define NAME_LEN 0xa0
#define VERSION "2.4.36"
#define ALGO 17			/* decision by voice power alone */
#define DEV_TYPE 8		/* LX06 */
#define MAX_PEERS 8
#define RECENT_MS 1000		/* a peer's wake-up this old still belongs to the same words */
#ifndef AWAKE_MS
#define AWAKE_MS 15000		/* no power save for so long after the last sign of a conversation: covers the answer */
#endif
#define REJOIN_MS 60000		/* no heartbeat at all: join the group again (Wi-Fi may have dropped it) */

enum { MSG_WAKEUP = 1, MSG_QUERY = 3, MSG_INFO = 4, MSG_NOTIFY = 5, MSG_MUTE = 6, MSG_ACK = 0x40 };

struct peer {
	ENetPeer *link;		/* NULL: free slot */
	struct in_addr ip;
	uint16_t port;
	int up;
	int member;		/* sent its device_info: takes part */
	int muted;
	char name[32], group[64], bssid[32];
	uint64_t uid;
	long long query_ms;	/* when to ask (again) for its device_info */
	float power;		/* its last wake-up */
	long long heard_ms;	/* ... 0: none, or already used */
};

static struct {
	const char *iface, *event_path;
	int wait_ms, verbose;
	float gain, sure;
	ENetHost *host;
	struct peer peer[MAX_PEERS];
	char sn[32];
	int group_fd, ev_fd;
	long long group_ms, ev_retry_ms;
	int arbiter;		/* what audiod was told */
	char ev_buf[512];
	int ev_len;
	uint32_t seq;
	int muted;
	int ps_fd;		/* to the power save process */
	long long awake_ms;	/* until when power save stays off; 0: it is on */
	/* the wake word being decided */
	int pending;
	float power;
	long long start_ms;
} S = { .iface = "wlan0", .event_path = "/run/lx06-audiod/event", .wait_ms = 300, .gain = 1, .sure = 0,
	.group_fd = -1, .ev_fd = -1, .ps_fd = -1 };

static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static long long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static uint64_t wall_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return t.tv_sec * 1000ULL + t.tv_nsec / 1000000;
}

/* ---- protobuf ---- */

struct buf { uint8_t b[512]; size_t n; };

static void put(struct buf *o, const void *p, size_t n)
{
	if (n > sizeof o->b - o->n) return;	/* our own messages are far smaller */
	memcpy(o->b + o->n, p, n);
	o->n += n;
}

static void put_varint(struct buf *o, uint64_t v)
{
	uint8_t c;
	do {
		c = v & 127;
		v >>= 7;
		if (v) c |= 128;
		put(o, &c, 1);
	} while (v);
}

static void put_int(struct buf *o, int id, uint64_t v) { put_varint(o, id << 3); put_varint(o, v); }

static void put_bytes(struct buf *o, int id, const void *p, size_t n)
{
	put_varint(o, id << 3 | 2);
	put_varint(o, n);
	put(o, p, n);
}

static void put_str(struct buf *o, int id, const char *s) { put_bytes(o, id, s, strlen(s)); }

static void put_float(struct buf *o, int id, float v)
{
	uint32_t u;
	memcpy(&u, &v, 4);
	uint8_t le[4] = { u, u >> 8, u >> 16, u >> 24 };
	put_varint(o, id << 3 | 5);
	put(o, le, 4);
}

struct field { int id; uint64_t v; const uint8_t *p; size_t n; };	/* p: length-delimited */

static int get_varint(const uint8_t **p, const uint8_t *end, uint64_t *v)
{
	*v = 0;
	for (int s = 0; s < 64; s += 7) {
		if (*p == end) return -1;
		uint8_t c = *(*p)++;
		*v |= (uint64_t)(c & 127) << s;
		if (c < 128) return 0;
	}
	return -1;
}

/* Next field: 1, end of the message: 0, malformed: -1 */
static int get_field(const uint8_t **p, const uint8_t *end, struct field *f)
{
	uint64_t t;
	if (*p == end) return 0;
	if (get_varint(p, end, &t) || t >> 3 > 1000 || !(t >> 3)) return -1;
	*f = (struct field){ .id = (int)(t >> 3) };
	size_t left, fixed = 0;
	switch (t & 7) {
	case 0: return get_varint(p, end, &f->v) ? -1 : 1;
	case 1: fixed = 8; break;
	case 5: fixed = 4; break;
	case 2:
		if (get_varint(p, end, &t) || t > (size_t)(end - *p)) return -1;
		f->p = *p;
		f->n = t;
		*p += t;
		return 1;
	default: return -1;
	}
	left = end - *p;
	if (left < fixed) return -1;
	for (size_t i = 0; i < fixed; i++) f->v |= (uint64_t)(*p)[i] << 8 * i;
	*p += fixed;
	return 1;
}

static uint32_t sum(const uint8_t *p, size_t n)
{
	uint32_t s = 0;
	while (n--) s += *p++;
	return s;
}

static void copy_str(char *dst, size_t size, const struct field *f)
{
	size_t n = f->n < size ? f->n : size - 1;
	if (!f->p) n = 0;
	else memcpy(dst, f->p, n);
	dst[n] = 0;
}

/* ---- messages out ---- */

static void send_msg(struct peer *p, int type, const struct buf *content)
{
	struct buf h = { .n = 0 }, m = { .n = 0 };
	put_str(&h, 1, "mispeech_x");
	put_str(&h, 2, VERSION);
	put_int(&h, 3, type);
	put_int(&h, 4, sum(content->b, content->n));
	put_bytes(&m, 1, h.b, h.n);
	put_bytes(&m, 2, content->b, content->n);

	ENetPacket *k = enet_packet_create(NULL, NAME_LEN + 4 + m.n, ENET_PACKET_FLAG_RELIABLE);
	if (!k) return;
	memset(k->data, 0, NAME_LEN);
	memcpy(k->data, NAME, sizeof NAME - 1);
	for (int i = 0; i < 4; i++) k->data[NAME_LEN + i] = m.n >> 8 * i;
	memcpy(k->data + NAME_LEN + 4, m.b, m.n);
	if (enet_peer_send(p->link, 0, k)) enet_packet_destroy(k);
}

static void send_query(struct peer *p)
{
	struct buf c = { .n = 0 };
	put_int(&c, 1, 0);
	send_msg(p, MSG_QUERY, &c);
	p->query_ms = mono_ms() + 3000;
}

static void send_info(struct peer *p, int type)
{
	struct buf c = { .n = 0 };
	put_str(&c, 1, "lx06");
	put_str(&c, 2, p->group);
	put_int(&c, 3, 0);			/* dev_ability */
	put_int(&c, 4, ALGO);
	put_str(&c, 5, "xiaomi");
	put_str(&c, 6, S.sn);
	put_int(&c, 7, 1);			/* timesync */
	put_int(&c, 8, 130);			/* ts_score */
	put_int(&c, 9, S.muted);
	put_int(&c, 11, 0);			/* priority */
	put_str(&c, 12, "1.0.0");		/* rom_version */
	put_str(&c, 13, VERSION);
	put_str(&c, 14, p->bssid);
	put_int(&c, 15, p->uid);
	put_int(&c, 16, 0);			/* same_wifi_space */
	send_msg(p, type, &c);
}

static void send_ack(struct peer *p, int what, uint64_t seq)
{
	struct buf c = { .n = 0 };
	put_int(&c, 1, seq);
	put_int(&c, 2, what);
	put_int(&c, 3, 0);
	put_int(&c, 4, wall_ms());
	put_int(&c, 5, 0);
	send_msg(p, MSG_ACK, &c);
}

static void send_wakeup(struct peer *p, float power)
{
	struct buf a = { .n = 0 }, c = { .n = 0 };
	uint64_t now = wall_ms();
	put_float(&a, 1, power);
	for (int id = 2; id <= 4; id++) put_float(&a, id, 0);	/* level, noise, snr: not used by the decision */
	put_int(&a, 5, DEV_TYPE);
	put_str(&a, 6, "lx06");
	put_int(&c, 1, 0);
	put_int(&c, 2, ALGO);
	put_bytes(&c, 3, a.b, a.n);
	put_int(&c, 4, now);
	put_str(&c, 5, S.sn);
	put_int(&c, 7, now);
	put_int(&c, 8, S.seq);
	put_int(&c, 10, 0);			/* priority */
	put_int(&c, 13, 0);			/* dynamic_timeout */
	put_int(&c, 15, 0);			/* priority_switch */
	send_msg(p, MSG_WAKEUP, &c);
}

static void send_notify(struct peer *p)
{
	struct buf c = { .n = 0 };
	uint64_t now = wall_ms();
	put_int(&c, 1, now);
	put_str(&c, 2, S.sn);
	put_int(&c, 3, now);
	put_int(&c, 4, S.seq);
	send_msg(p, MSG_NOTIFY, &c);
}

/* ---- Wi-Fi power save ---- */

static void ps_process(int fd)
{
	char c;
	int on = 1, failed = 0;
	signal(SIGINT, SIG_IGN);	/* ends with the parent, after switching power save on again */
	signal(SIGTERM, SIG_IGN);
	for (;;) {
		ssize_t n = read(fd, &c, 1);
		if (n < 0 && errno == EINTR) continue;
		int want = n == 1 ? c == '1' : 1;
		if (want != on) {
			long long t = mono_ms();
			int e = power_save(S.iface, want);
			t = mono_ms() - t;
			if (e && !failed) syslog(LOG_WARNING, "Wi-Fi power save: %s", strerror(-e));
			else if (S.verbose || t > 150) syslog(LOG_INFO, "power save %s after %lld ms", want ? "on" : "off", t);
			failed = e != 0;
			on = want;
		}
		if (n != 1) _exit(0);
	}
}

static int ps_start(void)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (!pid) {
		close(p[1]);
		ps_process(p[0]);
	}
	close(p[0]);
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	S.ps_fd = p[1];
	return 0;
}

static void ps_set(int on)
{
	if (write(S.ps_fd, on ? "1" : "0", 1) < 0 && errno == EPIPE) quit = 1;	/* supervised: both start again */
}

/* Listen all the time for ms more instead of only when the access point calls */
static void stay_awake(int ms)
{
	if (!S.awake_ms) ps_set(0);
	S.awake_ms = mono_ms() + ms;
}

static int run_as(const char *user)
{
	const struct passwd *w = getpwnam(user);
	return !w || initgroups(user, w->pw_gid) || setgid(w->pw_gid) || setuid(w->pw_uid) ? -1 : 0;
}

/* ---- audiod ---- */

static void tell_audiod(const char *line)
{
	if (S.ev_fd >= 0 && write(S.ev_fd, line, strlen(line)) < 0 && errno != EAGAIN) {
		close(S.ev_fd);
		S.ev_fd = -1;
		S.ev_retry_ms = mono_ms() + 2000;
	}
}

static int taking_part(const struct peer *p) { return p->link && p->up && p->member && !p->muted; }

static void update_arbiter(void)
{
	int on = 0;
	for (int i = 0; i < MAX_PEERS; i++) on |= taking_part(&S.peer[i]);
	if (on == S.arbiter || S.ev_fd < 0) return;
	S.arbiter = on;
	tell_audiod(on ? "arbiter on\n" : "arbiter off\n");
	syslog(LOG_INFO, on ? "sharing wake words with other speakers" : "no other speaker");
}

static void verdict(int win, const char *why)
{
	S.pending = 0;
	tell_audiod(win ? "win\n" : "lose\n");
	char others[256] = "";
	size_t n = 0;
	for (int i = 0; i < MAX_PEERS; i++) {
		struct peer *p = &S.peer[i];
		if (!taking_part(p)) continue;
		if (win) send_notify(p);
		if (p->heard_ms && n < sizeof others)
			n += snprintf(others + n, sizeof others - n, " %s=%.3f(%+lldms)", p->name, p->power, p->heard_ms - S.start_ms);
		p->heard_ms = 0;
	}
	syslog(LOG_INFO, "%s after %lld ms: %s, power=%.3f%s", win ? "win" : "lose", mono_ms() - S.start_ms, why, S.power, others);
}

static void decide(void)
{
	if (!S.pending) return;
	int missing = 0;
	for (int i = 0; i < MAX_PEERS; i++) {
		const struct peer *p = &S.peer[i];
		if (!taking_part(p)) continue;
		if (!p->heard_ms || p->heard_ms < S.start_ms - RECENT_MS) missing = 1;
		else if (p->power > S.power) { verdict(0, "another is closer"); return; }
	}
	if (!missing) verdict(1, "closest");
	else if (S.sure > 0 && S.power >= S.sure) verdict(1, "certainly closest");
	else if (mono_ms() - S.start_ms >= S.wait_ms) verdict(1, "nobody else heard it");
}

static void on_event(const char *line)
{
	float power;
	int muted;
	if (!strncmp(line, "heard", 5) || !strncmp(line, "wakeup", 6) || !strncmp(line, "vad", 3)) stay_awake(AWAKE_MS);
	if (sscanf(line, "heard power=%f", &power) == 1) {
		S.power = power * S.gain;
		S.start_ms = mono_ms();
		S.pending = 1;
		S.seq++;
		for (int i = 0; i < MAX_PEERS; i++) {
			struct peer *p = &S.peer[i];
			if (p->heard_ms && p->heard_ms < S.start_ms - RECENT_MS) p->heard_ms = 0;
			if (taking_part(p)) send_wakeup(p, S.power);
		}
		enet_host_flush(S.host);
		decide();
	} else if (sscanf(line, "mute %d", &muted) == 1) {
		S.muted = muted != 0;
		S.pending = 0;
		for (int i = 0; i < MAX_PEERS; i++)
			if (S.peer[i].up && S.peer[i].member) send_info(&S.peer[i], MSG_MUTE);
	}
}

static void audiod_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", S.event_path);
	S.ev_retry_ms = mono_ms() + 2000;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return; }
	S.ev_fd = fd;
	S.ev_len = 0;
	S.arbiter = S.pending = 0;
}

static void audiod_read(void)
{
	ssize_t n = read(S.ev_fd, S.ev_buf + S.ev_len, sizeof S.ev_buf - 1 - S.ev_len);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
	if (n <= 0) {
		close(S.ev_fd);
		S.ev_fd = -1;
		S.ev_retry_ms = mono_ms() + 1000;
		return;
	}
	S.ev_len += n;
	S.ev_buf[S.ev_len] = 0;
	char *s = S.ev_buf, *nl;
	while ((nl = strchr(s, '\n'))) {
		*nl = 0;
		on_event(s);
		s = nl + 1;
	}
	S.ev_len -= s - S.ev_buf;
	memmove(S.ev_buf, s, S.ev_len);
	if (S.ev_len == sizeof S.ev_buf - 1) S.ev_len = 0;
}

/* ---- the group ---- */

static void group_join(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(GROUP_PORT) };
	struct ip_mreqn m = { .imr_ifindex = if_nametoindex(S.iface) };
	int one = 1, zero = 0;
	S.group_ms = mono_ms();
	if (S.group_fd >= 0) close(S.group_fd);
	S.group_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (S.group_fd < 0) return;
	inet_aton(GROUP, &a.sin_addr);
	m.imr_multiaddr = a.sin_addr;
	setsockopt(S.group_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(S.group_fd, IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof zero);
	if (bind(S.group_fd, (struct sockaddr *)&a, sizeof a) ||
	    setsockopt(S.group_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m)) {
		close(S.group_fd);
		S.group_fd = -1;
		S.group_ms -= REJOIN_MS - 5000;		/* no network yet: again in 5 s */
	}
}

static void drop(struct peer *p)
{
	if (p->link) {
		p->link->data = NULL;
		enet_peer_reset(p->link);
	}
	memset(p, 0, sizeof *p);
	update_arbiter();
	decide();
}

static void heartbeat(const uint8_t *b, size_t n, struct in_addr from)
{
	if (n < HB_LEN || b[0] != 0xc0 || !b[1] || b[2]) return;
	if (sum(b + 7, HB_LEN - 7) != ((uint32_t)b[3] | b[4] << 8 | b[5] << 16 | (uint32_t)b[6] << 24)) return;
	if (memcmp(b + 15, &from, 4)) return;
	uint16_t port = b[21] | b[22] << 8;
	S.group_ms = mono_ms();
	struct peer *slot = NULL;
	for (int i = 0; i < MAX_PEERS; i++) {
		struct peer *p = &S.peer[i];
		if (!p->link) { if (!slot) slot = p; continue; }
		if (p->ip.s_addr != from.s_addr) continue;
		if (p->port == port) return;
		drop(p);				/* it restarted */
		slot = p;
		break;
	}
	if (!slot) return;
	ENetAddress a = { .host = from.s_addr, .port = port };
	slot->link = enet_host_connect(S.host, &a, 2, 0);
	if (!slot->link) return;
	slot->link->data = slot;
	slot->ip = from;
	slot->port = port;
}

static void group_read(void)
{
	uint8_t b[512];
	struct sockaddr_in from;
	socklen_t fl = sizeof from;
	ssize_t n;
	while ((n = recvfrom(S.group_fd, b, sizeof b, 0, (struct sockaddr *)&from, &fl)) >= 0) {
		heartbeat(b, n, from.sin_addr);
		fl = sizeof from;
	}
}

/* ---- messages in ---- */

static void on_info(struct peer *p, const uint8_t *b, const uint8_t *end)
{
	struct field f;
	int r, first = !p->member, algo = 0;
	while ((r = get_field(&b, end, &f)) > 0) switch (f.id) {
	case 1: copy_str(p->name, sizeof p->name, &f); break;
	case 2: copy_str(p->group, sizeof p->group, &f); break;
	case 4: algo = (int)f.v; break;
	case 9: p->muted = f.v != 0; break;
	case 14: copy_str(p->bssid, sizeof p->bssid, &f); break;
	case 15: p->uid = f.v; break;
	}
	if (r < 0) return;
	for (char *c = p->name; *c; c++) if (*c < 33 || *c > 126) *c = '?';
	p->member = 1;
	p->query_ms = 0;
	if (first) {
		syslog(LOG_INFO, "found %s at %s, algorithm %d%s", p->name, inet_ntoa(p->ip), algo, p->muted ? ", muted" : "");
		send_info(p, MSG_INFO);
	}
	update_arbiter();
	decide();
}

static void on_wakeup(struct peer *p, const uint8_t *b, const uint8_t *end)
{
	struct field f, g;
	uint64_t seq = 0;
	int r, have = 0;
	float power = 0;
	while ((r = get_field(&b, end, &f)) > 0) {
		if (f.id == 8) seq = f.v;
		if (f.id != 3 || !f.p) continue;
		const uint8_t *a = f.p;
		while (get_field(&a, f.p + f.n, &g) > 0)
			if (g.id == 1) {
				uint32_t u = (uint32_t)g.v;
				memcpy(&power, &u, 4);
				have = 1;
			}
	}
	if (r < 0 || !have || !(power >= 0 && power < 1e9f)) return;
	send_ack(p, 2, seq);
	p->power = power;
	p->heard_ms = mono_ms();
	if (!S.pending) syslog(LOG_INFO, "%s heard the wake word, power=%.3f", p->name, power);
	decide();
}

static void on_message(struct peer *p, const uint8_t *b, size_t n)
{
	if (n < NAME_LEN + 4 || memcmp(b, NAME, sizeof NAME)) return;
	b += NAME_LEN;
	uint32_t len = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24, check = 0;
	if (len > n - NAME_LEN - 4) return;
	const uint8_t *q = b + 4, *end = q + len;
	struct field f, h, content = { 0 };
	int type = 0, r;
	while ((r = get_field(&q, end, &f)) > 0) {
		if (f.id == 2 && f.p) content = f;
		if (f.id != 1 || !f.p) continue;
		const uint8_t *a = f.p;
		while (get_field(&a, f.p + f.n, &h) > 0) {
			if (h.id == 3) type = (int)h.v;
			if (h.id == 4) check = (uint32_t)h.v;
		}
	}
	if (r < 0 || !content.p || check != sum(content.p, content.n)) return;
	if (S.verbose) fprintf(stderr, "%s: type %d, %zu bytes\n", inet_ntoa(p->ip), type, content.n);
	switch (type) {
	case MSG_QUERY: if (p->member) send_info(p, MSG_INFO); break;
	case MSG_INFO:
	case MSG_MUTE: on_info(p, content.p, content.p + content.n); break;
	case MSG_WAKEUP: on_wakeup(p, content.p, content.p + content.n); break;
	case MSG_NOTIFY:	/* it answers, whatever the numbers say */
		if (S.pending) verdict(0, "another already answers");
		break;
	}
}

static void links(void)
{
	ENetEvent e;
	while (enet_host_service(S.host, &e, 0) > 0) {
		struct peer *p = e.peer->data;
		if (e.type == ENET_EVENT_TYPE_CONNECT) {
			if (!p) { enet_peer_disconnect(e.peer, 0); continue; }	/* called us: we do the calling */
			p->up = 1;
			enet_peer_timeout(e.peer, 16, 3000, 8000);
			send_query(p);
		} else if (e.type == ENET_EVENT_TYPE_DISCONNECT) {
			if (!p) continue;
			if (p->member) syslog(LOG_INFO, "lost %s", p->name);
			drop(p);		/* the next heartbeat connects again */
		} else if (e.type == ENET_EVENT_TYPE_RECEIVE) {
			if (p) on_message(p, e.packet->data, e.packet->dataLength);
			enet_packet_destroy(e.packet);
		}
	}
}

/* ---- main ---- */

static void serial(void)
{
	char path[128], mac[32] = "";
	snprintf(path, sizeof path, "/sys/class/net/%s/address", S.iface);
	FILE *f = fopen(path, "r");
	if (f) { if (!fgets(mac, sizeof mac, f)) mac[0] = 0; fclose(f); }
	int n = snprintf(S.sn, sizeof S.sn, "lx06os-");
	for (const char *c = mac; *c && n < (int)sizeof S.sn - 1; c++)
		if (*c != ':' && *c != '\n') S.sn[n++] = *c;
	S.sn[n] = 0;
}

int main(int argc, char **argv)
{
	int opt;
	const char *user = NULL;
	while ((opt = getopt(argc, argv, "i:e:w:g:c:u:vh")) != -1) switch (opt) {
	case 'i': S.iface = optarg; break;
	case 'e': S.event_path = optarg; break;
	case 'w': S.wait_ms = atoi(optarg); break;
	case 'g': S.gain = strtof(optarg, NULL); break;
	case 'c': S.sure = strtof(optarg, NULL); break;
	case 'u': user = optarg; break;
	case 'v': S.verbose = 1; break;
	default:
		fprintf(stderr, "usage: %s [-i interface] [-e audiod_event_socket] [-w wait_ms (300)]\n"
				"          [-g gain on our voice power (1)] [-c power from which not to wait (0: always wait)]\n"
				"          [-u run as this user] [-v]\n", argv[0]);
		return 2;
	}
	openlog("lx06-nearest", LOG_PID | (S.verbose ? LOG_PERROR : 0), LOG_DAEMON);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (ps_start() || (user && run_as(user))) {
		fprintf(stderr, "cannot start as %s: %s\n", user ? user : "ourselves", strerror(errno));
		return 1;
	}
	serial();
	if (enet_initialize() || !(S.host = enet_host_create(NULL, 2 * MAX_PEERS, 2, 0, 0))) {
		fprintf(stderr, "enet: cannot open a socket\n");
		return 1;
	}
	S.host->maximumPacketSize = 4096;
	group_join();
	audiod_connect();

	while (!quit) {
		struct pollfd fds[3] = { { .fd = S.host->socket, .events = POLLIN }, { .fd = S.group_fd, .events = POLLIN },
					 { .fd = S.ev_fd, .events = POLLIN } };
		int timeout = 200;	/* ENet's own timers: pings and retransmissions */
		if (S.pending) {
			long long left = S.start_ms + S.wait_ms - mono_ms();
			timeout = left < 0 ? 0 : left < 20 ? (int)left : 20;
		}
		poll(fds, 3, timeout);
		if (S.group_fd >= 0 && fds[1].revents) group_read();
		if (S.ev_fd >= 0 && fds[2].revents) audiod_read();
		links();
		decide();
		long long now = mono_ms();
		for (int i = 0; i < MAX_PEERS; i++)
			if (S.peer[i].up && S.peer[i].query_ms && now >= S.peer[i].query_ms) send_query(&S.peer[i]);
		if (now - S.group_ms >= REJOIN_MS) group_join();
		if (S.awake_ms && now >= S.awake_ms) { S.awake_ms = 0; ps_set(1); }
		if (S.ev_fd < 0 && now >= S.ev_retry_ms) audiod_connect();
		update_arbiter();
		enet_host_flush(S.host);
	}
	tell_audiod("arbiter off\n");
	for (int i = 0; i < MAX_PEERS; i++) if (S.peer[i].link) enet_peer_disconnect_now(S.peer[i].link, 0);
	enet_host_destroy(S.host);
	return 0;
}
