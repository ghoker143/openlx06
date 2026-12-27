/* Xiaomi's mina push channel: the stock messagingagent (libxiaomi_mosquitto + liblibma), read from its code and
 * checked against a capture of the stock agent while the Mi Home app changed volume and sleep mode.
 *
 * MQTT 3.1 ("MQIsdp", level 3) over plain TCP to the broker (CN: port 1883, no TLS), client id = device_id,
 * clean session, keepalive 60 s, no username/password. Login is a challenge:
 *   <- CONNACK rc 6 + [u16 len][challenge text]
 *   -> PUBLISH "xqcc" [01 07 01][u16 20][HMAC-SHA1(key = channel_secret text, challenge)]
 *   <- PUBLISH <device_id> [01 08 01] (accepted)  -> SUBSCRIBE <device_id> QoS 2
 * Payloads both ways are sealed with the channel secret (base64 of 32 bytes: AES-128 key | HMAC key):
 *   [ver 2|3][IV 16][ver 3: str device_id][str AES-128-CBC/PKCS7(plain)][HMAC-SHA1 over all before, 20]
 *   str = length-prefixed bytes; length: 1xxxxxxx (7 bit) | 01xxxxxx +1 byte | 001xxxxx +2 | 0001xxxx +3
 * Plain messages start with [type][version 1]:
 *   down 5  request: str x5 = request info (opaque, echoed), reply topic, URI, HTTP method, query string
 *   up   6  reply:   [u16 elapsed ms][str URI][str request info][u16 error type][str body JSON]
 *   up   9  presence: str rom version, str hardware            (to "xqac" every 90 s)
 *   up   10 device info: str JSON {"id","rom","channel",...}   (to "xqac" after login; acked by down 11)
 * The app's settings arrive as URI /internal/ubus, query path=<ubus object>&method=..&message=<JSON>&
 * request_id=..; the reply body is {"code":0,"data":<ubus reply>} or {"code":<error>}.
 * Admin sync and unbind apply to the subscribed mina device ID. The other stock URIs
 * (ota, upload_log, repair, ...) are answered "unsupported" (604).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../lx06-assistant/src/backend.h"
#include "../../lx06-assistant/src/net.h"
#include "mina.h"
#include "minareg.h"

#define CONNECT_TIMEOUT_MS 10000
#define KEEPALIVE_S 60
#define RX_TIMEOUT_MS (KEEPALIVE_S * 1500)
#define LOGIN_TIMEOUT_MS 20000
#define BACKOFF_MIN_MS 2000
#define BACKOFF_MAX_MS 300000
#define MAX_PACKET (256 * 1024)
#define ROM_VERSION "1.94.13"
#define HARDWARE "LX06"

enum { S_DOWN, S_CONNACK, S_CHALLENGE, S_SUBACK, S_ONLINE };

struct mina_req {
	struct mina *m;
	char *topic, *uri;
	unsigned char *info;
	size_t info_len;
	long long t0;
};

struct mina {
	long long ping_at;	/* last PINGREQ */
	struct mina_cb cb;
	const struct config *cfg;
	char *admin_path;
	long long owner;
	pid_t admin_pid;
	int admin_fd, revoked;
	char devid[64], secret[128], host[128], port[8];
	unsigned char aes_key[16], mac_key[16];
	int presence_s;
	int fd, state;
	long long next_try, backoff, last_rx, last_tx, next_presence, login_deadline;
	unsigned char *rx;
	size_t rx_len;
	unsigned short pkt_id;
};

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* ---- byte strings ---- */

struct buf { unsigned char *p; size_t len, cap; };

static int put(struct buf *b, const void *d, size_t n)
{
	if (b->len + n > b->cap) {
		size_t c = b->cap ? b->cap * 2 : 256;
		while (c < b->len + n) c *= 2;
		unsigned char *q = realloc(b->p, c);
		if (!q) return -1;
		b->p = q;
		b->cap = c;
	}
	memcpy(b->p + b->len, d, n);
	b->len += n;
	return 0;
}

static int put8(struct buf *b, unsigned v) { unsigned char c = (unsigned char)v; return put(b, &c, 1); }
static int put16(struct buf *b, unsigned v) { unsigned char c[2] = { (unsigned char)(v >> 8), (unsigned char)v }; return put(b, c, 2); }

/* the agent's length prefix: the number of leading zero bits gives the extra bytes, big endian */
static int put_len(struct buf *b, size_t n)
{
	unsigned char c[4];
	if (n < 0x80) { c[0] = 0x80 | n; return put(b, c, 1); }
	if (n < 0x4000) { c[0] = 0x40 | n >> 8; c[1] = n; return put(b, c, 2); }
	if (n < 0x200000) { c[0] = 0x20 | n >> 16; c[1] = n >> 8; c[2] = n; return put(b, c, 3); }
	if (n < 0x10000000) { c[0] = 0x10 | n >> 24; c[1] = n >> 16; c[2] = n >> 8; c[3] = n; return put(b, c, 4); }
	return -1;
}

static int put_str(struct buf *b, const void *d, size_t n) { return put_len(b, n) || put(b, d, n); }

/* reads a length-prefixed string at *p (< end); 0 or -1 */
static int get_str(const unsigned char **p, const unsigned char *end, const unsigned char **s, size_t *n)
{
	if (*p >= end) return -1;
	unsigned c = **p;
	int extra = 0;
	while (extra < 4 && !(c & (0x80 >> extra))) extra++;
	if (extra == 4 || end - *p < 1 + extra) return -1;
	size_t v = c & (0xff >> (extra + 1));
	for (int i = 1; i <= extra; i++) v = v << 8 | (*p)[i];
	*p += 1 + extra;
	if ((size_t)(end - *p) < v) return -1;
	*s = *p;
	*n = v;
	*p += v;
	return 0;
}

/* ---- message sealing (liblibma ma_message_cipher.c) ---- */

static int seal(const struct mina *m, const unsigned char *plain, size_t n, struct buf *out)
{
	unsigned char iv[16], *ct = malloc(n + 32), mac[20];
	int l1 = 0, l2 = 0, rc = -1;
	EVP_CIPHER_CTX *x = EVP_CIPHER_CTX_new();
	if (!ct || !x || RAND_bytes(iv, sizeof iv) != 1) goto out;
	if (EVP_EncryptInit_ex(x, EVP_aes_128_cbc(), NULL, m->aes_key, iv) != 1 ||
	    EVP_EncryptUpdate(x, ct, &l1, plain, (int)n) != 1 || EVP_EncryptFinal_ex(x, ct + l1, &l2) != 1)
		goto out;
	out->len = 0;
	if (put8(out, 3) || put(out, iv, 16) || put_str(out, m->devid, strlen(m->devid)) ||
	    put_str(out, ct, (size_t)(l1 + l2)))
		goto out;
	if (!HMAC(EVP_sha1(), m->mac_key, 16, out->p, out->len, mac, NULL) || put(out, mac, 20)) goto out;
	rc = 0;
out:
	EVP_CIPHER_CTX_free(x);
	free(ct);
	return rc;
}

/* returns the plain text (malloc, *n) or NULL */
static unsigned char *unseal(const struct mina *m, const unsigned char *d, size_t n, size_t *pn)
{
	unsigned char mac[20];
	if (n < 1 + 16 + 1 + 20 || (d[0] != 2 && d[0] != 3)) return NULL;
	if (!HMAC(EVP_sha1(), m->mac_key, 16, d, n - 20, mac, NULL) || CRYPTO_memcmp(mac, d + n - 20, 20)) {
		fprintf(stderr, "mina: message with a bad signature\n");
		return NULL;
	}
	const unsigned char *p = d + 17, *end = d + n - 20, *s, *ct;
	size_t sl, cl;
	if (d[0] == 3 && get_str(&p, end, &s, &sl)) return NULL;
	if (get_str(&p, end, &ct, &cl) || !cl || cl % 16) return NULL;
	unsigned char *out = malloc(cl + 16);
	int l1 = 0, l2 = 0, ok = 0;
	EVP_CIPHER_CTX *x = EVP_CIPHER_CTX_new();
	if (out && x && EVP_DecryptInit_ex(x, EVP_aes_128_cbc(), NULL, m->aes_key, d + 1) == 1 &&
	    EVP_DecryptUpdate(x, out, &l1, ct, (int)cl) == 1 && EVP_DecryptFinal_ex(x, out + l1, &l2) == 1)
		ok = 1;
	EVP_CIPHER_CTX_free(x);
	if (!ok) { free(out); return NULL; }
	*pn = (size_t)(l1 + l2);
	return out;
}

/* ---- MQTT ---- */

static void drop(struct mina *m, const char *why);

static int send_packet(struct mina *m, unsigned type_flags, const struct buf *body)
{
	struct buf b = { 0 };
	size_t rl = body ? body->len : 0;
	int rc = put8(&b, type_flags);
	do {
		unsigned char c = rl & 127;
		rl >>= 7;
		if (rl) c |= 128;
		rc |= put8(&b, c);
	} while (rl);
	if (body && body->len) rc |= put(&b, body->p, body->len);
	if (!rc) rc = net_write_all(m->fd, b.p, b.len);
	free(b.p);
	if (rc) { drop(m, "write failed"); return -1; }
	m->last_tx = now_ms();
	return 0;
}

static int publish(struct mina *m, const char *topic, const unsigned char *payload, size_t n)
{
	struct buf b = { 0 };
	int rc = put16(&b, (unsigned)strlen(topic)) || put(&b, topic, strlen(topic)) || put(&b, payload, n);
	if (!rc) rc = send_packet(m, 0x30, &b);	/* QoS 0, as the stock agent */
	free(b.p);
	return rc;
}

static int publish_sealed(struct mina *m, const char *topic, const struct buf *plain)
{
	struct buf s = { 0 };
	int rc = seal(m, plain->p, plain->len, &s);
	if (!rc) rc = publish(m, topic, s.p, s.len);
	else fprintf(stderr, "mina: cannot seal a message\n");
	free(s.p);
	return rc;
}

static void send_presence(struct mina *m)
{
	struct buf b = { 0 };
	if (!put8(&b, 9) && !put8(&b, 1) && !put_str(&b, ROM_VERSION, strlen(ROM_VERSION)) &&
	    !put_str(&b, HARDWARE, strlen(HARDWARE)))
		publish_sealed(m, "xqac", &b);
	free(b.p);
}

static void send_device_info(struct mina *m)
{
	char js[512];
	snprintf(js, sizeof js,
		 "{\"id\":\"%s\",\"rom\":\"" ROM_VERSION "\",\"channel\":\"release\",\"hardware\":\"" HARDWARE "\","
		 "\"cfe\":\"0.0.0\",\"linux\":\"0.0.0\",\"ramfs\":\"0.0.0\",\"sqafs\":\"0.0.0\",\"rootfs\":\"0.0.0\","
		 "\"countryCode\":\"CN\",\"hardwareCode\":\"\"}", m->devid);
	struct buf b = { 0 };
	if (!put8(&b, 10) && !put8(&b, 1) && !put_str(&b, js, strlen(js))) publish_sealed(m, "xqac", &b);
	free(b.p);
}

static void drop(struct mina *m, const char *why)
{
	if (m->fd >= 0) {
		close(m->fd);
		if (m->revoked) fprintf(stderr, "mina: subscription disabled (%s)\n", why);
		else fprintf(stderr, "mina: disconnected (%s), retry in %lld s\n", why, m->backoff / 1000);
	}
	m->fd = -1;
	m->state = S_DOWN;
	m->rx_len = 0;
	m->next_try = now_ms() + m->backoff;
	m->backoff = m->backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : m->backoff * 2;
}

static void try_connect(struct mina *m)
{
	if (!net_clock_set()) { m->next_try = now_ms() + NET_CLOCK_POLL_MS; return; }
	m->fd = net_connect_tcp(m->host, m->port, CONNECT_TIMEOUT_MS);
	if (m->fd < 0) {
		m->fd = -1;
		drop(m, "connect failed");
		return;
	}
	net_nonblock(m->fd, 1);
	struct buf b = { 0 };
	int rc = put16(&b, 6) || put(&b, "MQIsdp", 6) || put8(&b, 3) || put8(&b, 0x02) || put16(&b, KEEPALIVE_S) ||
		 put16(&b, (unsigned)strlen(m->devid)) || put(&b, m->devid, strlen(m->devid));
	m->state = S_CONNACK;
	m->last_rx = now_ms();
	m->login_deadline = m->last_rx + LOGIN_TIMEOUT_MS;
	if (!rc) send_packet(m, 0x10, &b);
	free(b.p);
}

/* ---- requests ---- */

static char *url_decode(const char *s, size_t n)
{
	char *o = malloc(n + 1), *q = o;
	if (!o) return NULL;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '%' && i + 2 < n) {
			char h[3] = { s[i + 1], s[i + 2], 0 }, *e;
			long v = strtol(h, &e, 16);
			if (!*e) { *q++ = (char)v; i += 2; continue; }
		}
		*q++ = s[i] == '+' ? ' ' : s[i];
	}
	*q = 0;
	return o;
}

/* value of key in a query string (malloc) or NULL */
static char *query_get(const char *q, const char *key)
{
	size_t kl = strlen(key);
	while (q && *q) {
		const char *amp = strchr(q, '&'), *end = amp ? amp : q + strlen(q);
		if ((size_t)(end - q) > kl && !strncmp(q, key, kl) && q[kl] == '=') return url_decode(q + kl + 1, (size_t)(end - q - kl - 1));
		q = amp ? amp + 1 : NULL;
	}
	return NULL;
}

static void req_free(struct mina_req *r)
{
	if (!r) return;
	free(r->topic);
	free(r->uri);
	free(r->info);
	free(r);
}

static void respond_body(struct mina *m, struct mina_req *r, const char *body)
{
	long long el = now_ms() - r->t0;
	struct buf b = { 0 };
	int rc = put8(&b, 6) || put8(&b, 1) || put16(&b, el > 65535 ? 65535 : (unsigned)el) ||
		 put_str(&b, r->uri, strlen(r->uri)) || put_str(&b, r->info, r->info_len) || put16(&b, 0) ||
		 put_str(&b, body, strlen(body));
	if (!rc && m->state == S_ONLINE) publish_sealed(m, r->topic, &b);
	free(b.p);
}

void mina_respond(struct mina *m, struct mina_req *r, int code, cJSON *result)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddNumberToObject(j, "code", code);
	if (result) cJSON_AddItemToObject(j, "data", result);
	char *s = cJSON_PrintUnformatted(j);
	if (s) respond_body(m, r, s);
	free(s);
	cJSON_Delete(j);
	req_free(r);
}

/* During re-provisioning the old subscription can receive unbind AFTER the new mina.id
 * has been installed. Never edit the identity, bind.pending or the OT/Wi-Fi settings here. */
static int save_admin(struct mina *m, long long uid, int revoked)
{
	struct config *id = config_load(config_get(m->cfg, "mina.identity", "/data/lx06/mina.id"));
	if (!id) return -1;
	int current = !strcmp(config_get(id, "device_id", ""), m->devid);
	config_free(id);
	if (!current) return 0;
	char *tmp;
	if (asprintf(&tmp, "%s.XXXXXX", m->admin_path) < 0) return -1;
	int fd = mkstemp(tmp), rc = -1;
	if (fd >= 0) {
		int ok = dprintf(fd, "device_id = %s\nuid = %lld\nrevoked = %d\n", m->devid, uid, revoked) > 0 && !fsync(fd);
		if (!close(fd) && ok && !rename(tmp, m->admin_path)) rc = 0;
		else unlink(tmp);
	}
	free(tmp);
	return rc;
}

/* Keep DNS and HTTPS off the local bus. Only the parent commits results, so a late
 * query cannot undo a subsequent unbind or write through a channel replacement. */
static int sync_admin(struct mina *m)
{
	if (m->admin_pid > 0) return 0;
	int fds[2];
	if (pipe2(fds, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (!pid) {
		close(fds[0]);
		signal(SIGTERM, SIG_DFL);
		alarm(12);
		long long uid = mina_super_admin(m->cfg, m->devid, m->secret, m->owner);
		_exit(uid >= 0 && write(fds[1], &uid, sizeof uid) == sizeof uid ? 0 : 1);
	}
	close(fds[1]);
	if (pid < 0) { close(fds[0]); return -1; }
	m->admin_pid = pid;
	m->admin_fd = fds[0];
	return 0;
}

pid_t mina_places_start(const struct mina *m, const char *dids, int *fd)
{
	int fds[2];
	if (!m || m->revoked || pipe2(fds, O_CLOEXEC)) return -1;
	pid_t pid = fork();
	if (!pid) {
		close(fds[0]);
		signal(SIGTERM, SIG_DFL);
		alarm(11);	/* the agent waits 12 s */
		/* known only once the app has asked for a sync (sync_admin) */
		long long owner = m->owner > 0 ? m->owner : mina_super_admin(m->cfg, m->devid, m->secret, 0);
		cJSON *a = owner > 0 ? mina_places(m->cfg, m->devid, m->secret, owner, dids) : NULL;
		char *s = a ? cJSON_PrintUnformatted(a) : NULL;
		for (size_t n = s ? strlen(s) : 0, k = 0; k < n; ) {
			ssize_t w = write(fds[1], s + k, n - k);
			if (w <= 0) _exit(1);
			k += (size_t)w;
		}
		_exit(!s);
	}
	close(fds[1]);
	if (pid < 0) { close(fds[0]); return -1; }
	*fd = fds[0];
	return pid;
}

static void admin_finish(struct mina *m, int cancel)
{
	if (m->admin_pid <= 0) return;
	if (cancel) kill(m->admin_pid, SIGKILL);
	int st;
	pid_t pid;
	do pid = waitpid(m->admin_pid, &st, cancel ? 0 : WNOHANG); while (pid < 0 && errno == EINTR);
	if (!pid) return;
	long long uid;
	if (!cancel && pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
	    read(m->admin_fd, &uid, sizeof uid) == sizeof uid) {
		if (save_admin(m, uid, 0)) fprintf(stderr, "mina: cannot save admin state\n");
		else { m->owner = uid; fprintf(stderr, "mina: admin status synced\n"); }
	}
	close(m->admin_fd);
	m->admin_pid = 0;
}

static void on_request(struct mina *m, const unsigned char *p, const unsigned char *end)
{
	const unsigned char *f[5];
	size_t fl[5];
	for (int i = 0; i < 5; i++)
		if (get_str(&p, end, &f[i], &fl[i])) { fprintf(stderr, "mina: malformed request\n"); return; }
	struct mina_req *r = calloc(1, sizeof *r);
	if (!r) return;
	r->m = m;
	r->t0 = now_ms();
	r->info = malloc(fl[0] ? fl[0] : 1);
	r->topic = strndup((const char *)f[1], fl[1]);
	r->uri = strndup((const char *)f[2], fl[2]);
	char *query = strndup((const char *)f[4], fl[4]);
	if (!r->info || !r->topic || !r->uri || !query || strlen(r->uri) != fl[2]) {
		req_free(r); free(query); return;
	}
	memcpy(r->info, f[0], fl[0]);
	r->info_len = fl[0];
	if (!strcmp(r->uri, "/internal/ubus")) {
		char *path = query_get(query, "path"), *method = query_get(query, "method"),
		     *msg = query_get(query, "message");
		cJSON *mj = msg && *msg ? cJSON_Parse(msg) : cJSON_CreateObject();
		fprintf(stderr, "mina: <- %s.%s %.120s\n", path ? path : "?", method ? method : "?", msg ? msg : "");
		if (!path || !*path) mina_respond(m, r, 901, NULL);	/* stock: 0x385 no path, 0x386 no method */
		else if (!method || !*method) mina_respond(m, r, 902, NULL);
		else if (!mj) mina_respond(m, r, 903, NULL);
		else if (m->cb.ubus) { m->cb.ubus(m->cb.ctx, r, path, method, mj); mj = NULL; }
		else mina_respond(m, r, 900, NULL);
		cJSON_Delete(mj);
		free(path);
		free(method);
		free(msg);
	} else if (!strcmp(r->uri, "/internal/sync_admin_status")) {
		fprintf(stderr, "mina: <- sync_admin_status\n");
		mina_respond(m, r, sync_admin(m) ? 604 : 0, NULL);
	} else if (!strcmp(r->uri, "/internal/unbind_device")) {
		admin_finish(m, 1);
		int rc = save_admin(m, 0, 1);
		mina_respond(m, r, rc ? 604 : 0, NULL);
		if (!rc) {
			m->revoked = 1;
			m->owner = 0;
			drop(m, "unbind_device");
		}
	} else if (!strcmp(r->uri, "/internal/ping")) {
		fprintf(stderr, "mina: <- ping\n");
		mina_respond(m, r, 0, NULL);
	} else {
		fprintf(stderr, "mina: <- %s (unsupported)\n", r->uri);
		mina_respond(m, r, 604, NULL);
	}
	free(query);
}

static void on_publish(struct mina *m, const char *topic, const unsigned char *pl, size_t n)
{
	if (n == 3 && pl[0] == 1 && pl[1] == 8 && pl[2] == 1) {	/* challenge accepted */
		if (m->state != S_CHALLENGE) return;
		struct buf b = { 0 };
		m->pkt_id = (unsigned short)(m->pkt_id % 65535 + 1);
		if (!put16(&b, m->pkt_id) && !put16(&b, (unsigned)strlen(m->devid)) &&
		    !put(&b, m->devid, strlen(m->devid)) && !put8(&b, 2)) {
			m->state = S_SUBACK;
			send_packet(m, 0x82, &b);
		}
		free(b.p);
		return;
	}
	size_t pn = 0;
	unsigned char *plain = unseal(m, pl, n, &pn);
	if (!plain) { fprintf(stderr, "mina: undecodable message on %s (%zu bytes)\n", topic, n); return; }
	if (pn >= 2 && plain[1] == 1 && plain[0] == 5) {
		if (m->state == S_ONLINE && !strcmp(topic, m->devid)) on_request(m, plain + 2, plain + pn);
	} else if (pn >= 2 && plain[0] == 11) ;	/* device info ack */
	else if (pn >= 2) fprintf(stderr, "mina: message type %d.%d ignored\n", plain[0], plain[1]);
	free(plain);
}

static void on_packet(struct mina *m, unsigned h, const unsigned char *b, size_t n)
{
	switch (h >> 4) {
	case 2:	/* CONNACK */
		if (n >= 2 && b[1] == 6 && n >= 4) {
			size_t cl = (size_t)b[2] << 8 | b[3];
			if (cl > n - 4) { drop(m, "bad challenge"); return; }
			unsigned char mac[20];
			struct buf r = { 0 };
			if (!HMAC(EVP_sha1(), m->secret, (int)strlen(m->secret), b + 4, cl, mac, NULL) ||
			    put8(&r, 1) || put8(&r, 7) || put8(&r, 1) || put16(&r, 20) || put(&r, mac, 20)) {
				free(r.p);
				drop(m, "challenge");
				return;
			}
			m->state = S_CHALLENGE;
			publish(m, "xqcc", r.p, r.len);
			free(r.p);
		} else if (n >= 2 && b[1] == 0) {	/* no challenge asked: subscribe directly */
			m->state = S_CHALLENGE;
			static const unsigned char ok[3] = { 1, 8, 1 };
			on_publish(m, "", ok, 3);
		} else {
			fprintf(stderr, "mina: broker refused the connection (%d)\n", n >= 2 ? b[1] : -1);
			drop(m, "refused");
		}
		break;
	case 3: {	/* PUBLISH */
		unsigned qos = h >> 1 & 3;
		if (n < 2) return;
		size_t tl = (size_t)b[0] << 8 | b[1], k = 2 + tl;
		unsigned id = 0;
		if (k > n) return;
		if (qos) {
			if (k + 2 > n) return;
			id = (unsigned)b[k] << 8 | b[k + 1];
			k += 2;
		}
		char *topic = strndup((const char *)b + 2, tl);
		if (qos) {
			struct buf a = { 0 };
			if (!put16(&a, id)) send_packet(m, qos == 1 ? 0x40 : 0x50, &a);	/* PUBACK / PUBREC */
			free(a.p);
		}
		if (topic && m->fd >= 0) on_publish(m, topic, b + k, n - k);
		free(topic);
		break;
	}
	case 6: {	/* PUBREL -> PUBCOMP */
		struct buf a = { 0 };
		if (n >= 2 && !put(&a, b, 2)) send_packet(m, 0x70, &a);
		free(a.p);
		break;
	}
	case 9:	/* SUBACK */
		if (m->state == S_SUBACK) {
			m->state = S_ONLINE;
			m->backoff = BACKOFF_MIN_MS;
			fprintf(stderr, "mina: online (%s:%s)\n", m->host, m->port);
			send_device_info(m);
			send_presence(m);
			m->next_presence = now_ms() + m->presence_s * 1000LL;
		}
		break;
	default:	/* PINGRESP, PUBACK, ... */
		break;
	}
}

void mina_handle(struct mina *m, const struct pollfd *p)
{
	if (m->fd < 0 || p->fd != m->fd || !p->revents) return;
	for (;;) {
		ssize_t r = recv(m->fd, m->rx + m->rx_len, MAX_PACKET - m->rx_len, MSG_DONTWAIT);
		if (r == 0) { drop(m, "closed by the broker"); return; }
		if (r < 0) {
			if (errno == EAGAIN || errno == EINTR) break;
			drop(m, strerror(errno));
			return;
		}
		m->rx_len += (size_t)r;
		m->last_rx = now_ms();
		for (;;) {	/* complete packets */
			size_t i = 1, rl = 0, mul = 1;
			if (m->rx_len < 2) break;
			while (i < m->rx_len && i < 5) {
				rl += (m->rx[i] & 127) * mul;
				mul *= 128;
				if (!(m->rx[i++] & 128)) break;
				if (i == 5) { drop(m, "bad packet"); return; }
			}
			if (m->rx[i - 1] & 128) break;	/* length incomplete */
			if (i + rl > MAX_PACKET) { drop(m, "packet too large"); return; }
			if (m->rx_len < i + rl) break;
			on_packet(m, m->rx[0], m->rx + i, rl);
			if (m->fd < 0) return;
			memmove(m->rx, m->rx + i + rl, m->rx_len - i - rl);
			m->rx_len -= i + rl;
		}
		if (m->rx_len == MAX_PACKET) { drop(m, "packet too large"); return; }
	}
}

/* ---- life cycle ---- */

struct mina *mina_new(const struct config *cfg, const struct mina_cb *cb)
{
	const char *path = config_get(cfg, "mina.identity", "/data/lx06/mina.id");
	struct config *id = config_load(path);
	const char *devid = config_get(id, "device_id", ""), *secret = config_get(id, "channel_secret", "");
	const char *host = config_get(cfg, "mina.broker_host", config_get(id, "broker_host", ""));
	const char *port = config_get(cfg, "mina.broker_port", config_get(id, "broker_port", "1883"));
	unsigned char raw[96];
	struct mina *m = NULL;
	int n = -1;
	if (*devid && *host && strlen(secret) < sizeof m->secret && strlen(devid) < sizeof m->devid)
		n = EVP_DecodeBlock(raw, (const unsigned char *)secret, (int)strlen(secret));
	if (n < 32 || !(m = calloc(1, sizeof *m)) || !(m->rx = malloc(MAX_PACKET))) {
		if (*devid || *secret) fprintf(stderr, "mina: bad identity\n");
		if (m) free(m);
		config_free(id);
		return NULL;
	}
	m->cb = *cb;
	m->cfg = cfg;
	m->fd = -1;
	if (asprintf(&m->admin_path, "%s.admin", path) < 0) {
		config_free(id);
		free(m->rx);
		free(m);
		return NULL;
	}
	struct config *admin = config_load(m->admin_path);
	if (!strcmp(config_get(admin, "device_id", ""), devid)) {
		m->revoked = config_int(admin, "revoked", 0);
		m->owner = atoll(config_get(admin, "uid", "0"));
	}
	config_free(admin);
	snprintf(m->devid, sizeof m->devid, "%s", devid);
	snprintf(m->secret, sizeof m->secret, "%s", secret);
	snprintf(m->host, sizeof m->host, "%s", host);
	snprintf(m->port, sizeof m->port, "%s", port);
	memcpy(m->aes_key, raw, 16);
	memcpy(m->mac_key, raw + 16, 16);
	OPENSSL_cleanse(raw, sizeof raw);
	config_free(id);
	m->presence_s = config_int(cfg, "mina.presence_interval", 90);
	if (m->presence_s < 10) m->presence_s = 10;
	m->backoff = BACKOFF_MIN_MS;
	m->next_try = now_ms();
	return m;
}

void mina_free(struct mina *m)
{
	if (!m) return;
	admin_finish(m, 1);
	free(m->admin_path);
	if (m->fd >= 0) close(m->fd);
	OPENSSL_cleanse(m->secret, sizeof m->secret);
	OPENSSL_cleanse(m->aes_key, sizeof m->aes_key);
	OPENSSL_cleanse(m->mac_key, sizeof m->mac_key);
	free(m->rx);
	free(m);
}

int mina_online(const struct mina *m) { return m && m->state == S_ONLINE; }

int mina_pollfd(struct mina *m, struct pollfd *p)
{
	if (!m || m->fd < 0) return 0;
	*p = (struct pollfd){ .fd = m->fd, .events = POLLIN };
	return 1;
}

int mina_timeout_ms(const struct mina *m)
{
	if (!m || m->revoked) return 60000;
	long long t = now_ms(), next;
	if (m->fd < 0) next = m->next_try;
	else {
		next = m->last_tx + KEEPALIVE_S * 1000LL;
		if (m->ping_at <= m->last_rx && m->last_rx + KEEPALIVE_S * 1000LL < next) next = m->last_rx + KEEPALIVE_S * 1000LL;
		if (m->last_rx + RX_TIMEOUT_MS < next) next = m->last_rx + RX_TIMEOUT_MS;
		if (m->state != S_ONLINE && m->login_deadline < next) next = m->login_deadline;
		if (m->state == S_ONLINE && m->next_presence < next) next = m->next_presence;
	}
	return next <= t ? 0 : next - t > 60000 ? 60000 : (int)(next - t);
}

void mina_tick(struct mina *m)
{
	if (!m || m->revoked) return;
	admin_finish(m, 0);
	long long t = now_ms();
	if (m->fd < 0) {
		if (t >= m->next_try) try_connect(m);
		return;
	}
	if (m->state != S_ONLINE && t >= m->login_deadline) { drop(m, "login timeout"); return; }
	if (t - m->last_rx > RX_TIMEOUT_MS) { drop(m, "broker silent"); return; }
	/* PINGREQ after a keepalive period without sending, and also without hearing anything: the presence
	 * messages count as sending but get no answer, so a ping timed from them alone came after the
	 * receive deadline and the link was dropped every few minutes */
	if ((t - m->last_tx >= KEEPALIVE_S * 1000LL ||
	     (t - m->last_rx >= KEEPALIVE_S * 1000LL && m->ping_at <= m->last_rx)) && !send_packet(m, 0xc0, NULL))
		m->ping_at = t;
	if (m->fd < 0) return;
	if (m->state == S_ONLINE && t >= m->next_presence) {
		send_presence(m);
		m->next_presence = t + m->presence_s * 1000LL;
	}
}
