/* Persistent OT session (the stock miio_client 4.3.9 "ots" part, captured with -l 0 and read from its code).
 *
 *   TCP ots.io.mi.com:443, TLS 1.2 PSK (PSK-AES128-GCM-SHA256), identity "DID=<did>", PSK = the 16-character
 *   miio key. Packets: 8-byte header [1][seq u16 BE][0][0][type][len u16 BE] + payload.
 *     up:   0 login [len][model]     2 keepalive (empty)     4 sync (u64 BE ms + 8 zero bytes)
 *           6 JSON request            7 JSON reply to a cloud request (its sequence)
 *     down: 1 login ack (one 0 byte = ok)   3 keepalive ack   5 sync ack   6/7 JSON (replies, requests)
 *   After login the stock client keeps the session with a keepalive every 16 s (the cloud moves it with
 *   miIO.dyna_params {"keepalive_interval":24}) and gives up after 45 s without anything from the cloud.
 *
 * The connect (DNS, TCP, handshake, sync, login) is done synchronously with short timeouts; afterwards the
 * socket is non-blocking and driven by the caller's poll loop. Lost sessions are re-opened with a backoff
 * of 2 s doubling up to 5 min.
 */
#define _GNU_SOURCE
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "../../lx06-assistant/src/backend.h"
#include "../../lx06-assistant/src/net.h"
#include "cloud.h"

enum { T_LOGIN = 0, T_LOGIN_ACK = 1, T_KPLV = 2, T_KPLV_ACK = 3, T_SYNC = 4, T_SYNC_ACK = 5, T_REQ = 6, T_REPLY = 7 };

#define CONNECT_TIMEOUT_MS 10000
#define KPLV_TIMEOUT_MS 45000
#define BACKOFF_MIN_MS 2000
#define BACKOFF_MAX_MS 300000
#define MAX_PAYLOAD 65535

struct cloud {
	struct cloud_cb cb;
	char did[32], model[64], host[160], port[8];
	char identity[64];
	unsigned char key[64];
	size_t key_len;
	SSL_CTX *ctx;
	SSL *ssl;
	int fd;
	int online;
	unsigned seq;
	long long next_try, backoff, last_rx, next_kplv;
	int kplv_ms;
	unsigned char rx[8 + MAX_PAYLOAD + 1];
	size_t rx_len;
};

static struct cloud *psk_owner;	/* the PSK callback has no user pointer of ours: one session per process */

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static unsigned psk_cb(SSL *ssl, const char *hint, char *identity, unsigned max_id, unsigned char *psk,
		       unsigned max_psk)
{
	(void)ssl;
	(void)hint;
	struct cloud *c = psk_owner;
	if (!c || strlen(c->identity) + 1 > max_id || c->key_len > max_psk) return 0;
	strcpy(identity, c->identity);
	memcpy(psk, c->key, c->key_len);
	return (unsigned)c->key_len;
}

struct cloud *cloud_new(const struct config *cfg, const struct cloud_cb *cb)
{
	struct config *id = config_load(config_get(cfg, "ot.identity", "/data/lx06/ot.id"));
	const char *did = config_get(id, "did", ""), *key = config_get(id, "key", "");
	const char *model = config_get(id, "model", "xiaomi.wifispeaker.lx06");
	struct cloud *c = NULL;
	if (!*did || !*key || strlen(did) >= sizeof c->did || strlen(key) >= sizeof c->key ||
	    strlen(model) >= sizeof c->model) {
		fprintf(stderr, "miot: identity missing or invalid (did, key)\n");
		goto out;
	}
	if (!(c = calloc(1, sizeof *c))) goto out;
	c->cb = *cb;
	c->fd = -1;
	c->seq = 1;
	c->kplv_ms = 16000;
	c->backoff = BACKOFF_MIN_MS;
	snprintf(c->did, sizeof c->did, "%s", did);
	snprintf(c->model, sizeof c->model, "%s", model);
	snprintf(c->identity, sizeof c->identity, "DID=%s", did);
	c->key_len = strlen(key);
	memcpy(c->key, key, c->key_len);
	char hp[160];
	snprintf(hp, sizeof hp, "%s", config_get(cfg, "ot.server", "ots.io.mi.com:443"));
	char *colon = strrchr(hp, ':');
	snprintf(c->port, sizeof c->port, "%s", colon ? colon + 1 : "443");
	if (colon) *colon = 0;
	snprintf(c->host, sizeof c->host, "%s", hp);
	if (!(c->ctx = SSL_CTX_new(TLS_client_method())) ||
	    !SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION) ||
	    !SSL_CTX_set_max_proto_version(c->ctx, TLS1_2_VERSION) ||
	    !SSL_CTX_set_cipher_list(c->ctx, "PSK-AES128-GCM-SHA256:PSK-AES128-CBC-SHA256")) {
		cloud_free(c);
		c = NULL;
		goto out;
	}
	SSL_CTX_set_psk_client_callback(c->ctx, psk_cb);
	psk_owner = c;
out:
	config_free(id);
	return c;
}

static void drop(struct cloud *c, const char *why)
{
	int was = c->online;
	if (c->ssl) { SSL_free(c->ssl); c->ssl = NULL; }	/* no close_notify: the peer is usually gone */
	if (c->fd >= 0) close(c->fd);
	c->fd = -1;
	c->online = 0;
	c->rx_len = 0;
	c->next_try = now_ms() + c->backoff;
	fprintf(stderr, "miot: cloud %s, retry in %lld s\n", why, c->backoff / 1000);
	c->backoff = c->backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : c->backoff * 2;
	if (was && c->cb.offline) c->cb.offline(c->cb.ctx);
}

void cloud_free(struct cloud *c)
{
	if (!c) return;
	if (c->ssl) SSL_free(c->ssl);
	if (c->fd >= 0) close(c->fd);
	if (c->ctx) SSL_CTX_free(c->ctx);
	OPENSSL_cleanse(c->key, sizeof c->key);
	if (psk_owner == c) psk_owner = NULL;
	free(c);
}

int cloud_online(const struct cloud *c) { return c && c->online; }
const char *cloud_did(const struct cloud *c) { return c ? c->did : ""; }
const char *cloud_model(const struct cloud *c) { return c ? c->model : ""; }
void cloud_set_keepalive(struct cloud *c, int s)
{
	if (s >= 5 && s <= 600) c->kplv_ms = s * 1000;
}

/* write a whole packet; the socket may be non-blocking, so wait for it (up to 5 s) */
static int send_pkt(struct cloud *c, unsigned seq, int type, const void *data, size_t len)
{
	unsigned char buf[8 + MAX_PAYLOAD];
	if (!c->ssl || len > MAX_PAYLOAD) return -1;
	buf[0] = 1;
	buf[1] = (unsigned char)(seq >> 8);
	buf[2] = (unsigned char)seq;
	buf[3] = buf[4] = 0;
	buf[5] = (unsigned char)type;
	buf[6] = (unsigned char)(len >> 8);
	buf[7] = (unsigned char)len;
	if (len) memcpy(buf + 8, data, len);
	long long deadline = now_ms() + 5000;
	for (;;) {
		int r = SSL_write(c->ssl, buf, (int)(len + 8));
		if (r == (int)(len + 8)) return 0;
		int e = SSL_get_error(c->ssl, r);
		if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return -1;
		long long left = deadline - now_ms();
		struct pollfd p = { .fd = c->fd, .events = e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT };
		if (left <= 0 || poll(&p, 1, (int)left) <= 0) return -1;
	}
}

/* blocking read of one packet during the connect (socket still blocking with SO_RCVTIMEO) */
static int recv_sync(struct cloud *c, int *type, size_t *len)
{
	size_t got = 0, need = 8;
	while (got < need) {
		int r = SSL_read(c->ssl, c->rx + got, (int)(need - got));
		if (r <= 0) return -1;
		got += (size_t)r;
		if (got == 8 && need == 8) need = 8 + ((size_t)c->rx[6] << 8 | c->rx[7]);
	}
	if (c->rx[0] != 1) return -1;
	*type = c->rx[5];
	*len = need - 8;
	c->rx[need] = 0;
	return 0;
}

static int try_connect(struct cloud *c)
{
	int type;
	size_t len;
	if (!net_clock_set()) { c->next_try = now_ms() + NET_CLOCK_POLL_MS; return -1; }
	if ((c->fd = net_connect_tcp(c->host, c->port, 5000)) < 0) { drop(c, "unreachable"); return -1; }
	struct timeval tv = { .tv_sec = CONNECT_TIMEOUT_MS / 1000 };
	setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	psk_owner = c;
	if (!(c->ssl = SSL_new(c->ctx)) || !SSL_set_fd(c->ssl, c->fd) || SSL_connect(c->ssl) != 1) {
		unsigned long e = ERR_get_error();
		char why[160];
		snprintf(why, sizeof why, "TLS-PSK handshake failed (%s)", e ? ERR_reason_error_string(e) : "closed");
		ERR_clear_error();
		drop(c, why);
		return -1;
	}
	struct timespec rt;
	clock_gettime(CLOCK_REALTIME, &rt);
	uint64_t ms = (uint64_t)rt.tv_sec * 1000 + (uint64_t)rt.tv_nsec / 1000000;
	unsigned char sync[16] = { 0 };
	for (int i = 0; i < 8; i++) sync[i] = (unsigned char)(ms >> (56 - 8 * i));
	if (send_pkt(c, c->seq++, T_SYNC, sync, sizeof sync)) { drop(c, "write failed"); return -1; }
	do {
		if (recv_sync(c, &type, &len)) { drop(c, "no sync ack"); return -1; }
	} while (type != T_SYNC_ACK);
	unsigned char login[1 + 64];
	login[0] = (unsigned char)strlen(c->model);
	memcpy(login + 1, c->model, login[0]);
	if (send_pkt(c, c->seq++, T_LOGIN, login, 1 + (size_t)login[0])) { drop(c, "write failed"); return -1; }
	do {
		if (recv_sync(c, &type, &len)) { drop(c, "no login ack"); return -1; }
	} while (type != T_LOGIN_ACK);
	if (!(len == 1 && c->rx[8] == 0)) {
		char why[256];
		snprintf(why, sizeof why, "login refused (%.200s)", len > 1 ? (char *)c->rx + 8 : "?");
		drop(c, why);
		return -1;
	}
	net_nonblock(c->fd, 1);
	c->online = 1;
	c->rx_len = 0;
	c->backoff = BACKOFF_MIN_MS;
	c->last_rx = now_ms();
	c->next_kplv = c->last_rx + c->kplv_ms;
	fprintf(stderr, "miot: cloud online (%s)\n", c->host);
	if (c->cb.online) c->cb.online(c->cb.ctx);
	return 0;
}

int cloud_pollfd(struct cloud *c, struct pollfd *p)
{
	if (!c->online) return 0;
	p->fd = c->fd;
	p->events = POLLIN;
	return 1;
}

static void dispatch(struct cloud *c)
{
	size_t off = 0;
	while (c->rx_len - off >= 8) {
		unsigned char *h = c->rx + off;
		size_t n = (size_t)h[6] << 8 | h[7];
		if (h[0] != 1) { drop(c, "protocol error"); return; }
		if (c->rx_len - off < 8 + n) break;
		int type = h[5];
		unsigned seq = (unsigned)h[1] << 8 | h[2];
		if ((type == T_REQ || type == T_REPLY) && n) {
			char *json = malloc(n + 1);
			if (json) {
				memcpy(json, h + 8, n);
				json[n] = 0;
				c->cb.message(c->cb.ctx, seq, json);
				free(json);
			}
			if (!c->online) return;	/* the callback may have dropped the session */
		}
		off += 8 + n;
	}
	memmove(c->rx, c->rx + off, c->rx_len - off);
	c->rx_len -= off;
}

void cloud_handle(struct cloud *c, const struct pollfd *p)
{
	if (!c->online || !(p->revents & (POLLIN | POLLERR | POLLHUP))) return;
	for (;;) {
		if (c->rx_len >= sizeof c->rx - 1) { drop(c, "oversized packet"); return; }
		int r = SSL_read(c->ssl, c->rx + c->rx_len, (int)(sizeof c->rx - 1 - c->rx_len));
		if (r > 0) {
			c->rx_len += (size_t)r;
			c->last_rx = now_ms();
			dispatch(c);
			if (!c->online) return;
			continue;
		}
		int e = SSL_get_error(c->ssl, r);
		if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return;
		ERR_clear_error();
		drop(c, "connection lost");
		return;
	}
}

int cloud_timeout_ms(const struct cloud *c)
{
	long long t = now_ms(), due;
	if (!c->online) due = c->next_try;
	else {
		due = c->next_kplv;
		if (c->last_rx + KPLV_TIMEOUT_MS < due) due = c->last_rx + KPLV_TIMEOUT_MS;
	}
	return due <= t ? 0 : (int)(due - t > 60000 ? 60000 : due - t);
}

void cloud_tick(struct cloud *c)
{
	long long t = now_ms();
	if (!c->online) {
		if (t >= c->next_try) try_connect(c);
		return;
	}
	if (t - c->last_rx > KPLV_TIMEOUT_MS) { drop(c, "keepalive timeout"); return; }
	if (t >= c->next_kplv) {
		c->next_kplv = t + c->kplv_ms;
		if (send_pkt(c, c->seq++, T_KPLV, NULL, 0)) drop(c, "write failed");
	}
}

int cloud_request(struct cloud *c, const char *json)
{
	if (!c->online) return -1;
	if (send_pkt(c, c->seq++, T_REQ, json, strlen(json))) { drop(c, "write failed"); return -1; }
	c->seq &= 0xffff;
	return 0;
}

int cloud_reply(struct cloud *c, unsigned seq, const char *json)
{
	if (!c->online) return -1;
	if (send_pkt(c, seq, T_REPLY, json, strlen(json))) { drop(c, "write failed"); return -1; }
	return 0;
}
