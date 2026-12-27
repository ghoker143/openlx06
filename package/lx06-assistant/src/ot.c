/* Device-cloud ("OT") client: renews the aivs token (the stock miio_client + miio_helper role).
 *
 * Captured from the stock miio_client 4.3.9 (-l 0 log) and its code (ots_*, d0_tls_open):
 *   TCP ots.io.mi.com:443, TLS 1.2 PSK (TLS-PSK-WITH-AES-128-GCM-SHA256), identity "DID=<did>", key = the
 *   device's 16-character miio key. Inside, packets of an 8-byte header + payload:
 *     [0] version 1  [1..2] sequence (big endian)  [3..4] 0  [5] type  [6..7] payload length (big endian)
 *   up:   0 login  [len][model]          down: 1 login ack (one 0 byte = ok, else JSON {"code":..})
 *         2 keepalive (empty)                  3 keepalive ack
 *         4 sync   u64 BE ms time + 8 zeros    5 sync ack (server time)
 *         6 request JSON {"id","method","params"}   6/7 JSON: replies {"id","result"} and cloud requests
 *         7 reply to a cloud request (same sequence)
 *   The token: {"method":"_sync.voicectrl_start","params":{}} -> {"result":{"sessionid","token","expire"(s)}}
 *   The stock miio_helper renews at half the lifetime (432000 s = 5 days).
 *
 * Here it runs as a short session (connect, sync, login, ask, close) in a child of lx06-assistant, or by hand
 * with `lx06-assistant -R`. Identity: ot.identity (key = value: did, key, model), private like aivs.id.
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "backend.h"
#include "net.h"
#include "ot.h"

#define OT_TIMEOUT_MS 15000

enum { T_LOGIN = 0, T_LOGIN_ACK = 1, T_KPLV = 2, T_KPLV_ACK = 3, T_SYNC = 4, T_SYNC_ACK = 5, T_REQ = 6, T_REPLY = 7 };

struct ot {
	SSL *ssl;
	int fd;
	unsigned seq;
	char identity[64];
	unsigned char key[64];
	size_t key_len;
};

static struct ot *psk_owner;	/* one session at a time (a child process) */

static unsigned psk_cb(SSL *ssl, const char *hint, char *identity, unsigned max_id, unsigned char *psk,
		       unsigned max_psk)
{
	(void)ssl;
	(void)hint;
	struct ot *o = psk_owner;
	if (!o || strlen(o->identity) + 1 > max_id || o->key_len > max_psk) return 0;
	strcpy(identity, o->identity);
	memcpy(psk, o->key, o->key_len);
	return (unsigned)o->key_len;
}

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int send_pkt(struct ot *o, unsigned seq, int type, const void *data, size_t len)
{
	uint8_t buf[4096];
	if (len > sizeof buf - 8) return -1;
	buf[0] = 1;
	buf[1] = (uint8_t)(seq >> 8);
	buf[2] = (uint8_t)seq;
	buf[3] = buf[4] = 0;
	buf[5] = (uint8_t)type;
	buf[6] = (uint8_t)(len >> 8);
	buf[7] = (uint8_t)len;
	if (len) memcpy(buf + 8, data, len);
	return SSL_write(o->ssl, buf, (int)(len + 8)) == (int)(len + 8) ? 0 : -1;
}

/* SSL_read exactly n bytes before the deadline */
static int read_full(struct ot *o, uint8_t *buf, size_t n, long long deadline)
{
	size_t got = 0;
	while (got < n) {
		int r = SSL_read(o->ssl, buf + got, (int)(n - got));
		if (r > 0) { got += (size_t)r; continue; }
		int e = SSL_get_error(o->ssl, r);
		if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) return -1;
		long long left = deadline - now_ms();
		if (left <= 0) return -1;
		struct pollfd p = { .fd = o->fd, .events = e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT };
		if (poll(&p, 1, (int)left) <= 0) return -1;
	}
	return 0;
}

/* one packet; payload NUL-terminated in buf (cap bytes) */
static int recv_pkt(struct ot *o, unsigned *seq, int *type, char *buf, size_t cap, size_t *len, long long deadline)
{
	uint8_t h[8];
	if (read_full(o, h, 8, deadline)) return -1;
	size_t n = (size_t)h[6] << 8 | h[7];
	if (h[0] != 1 || n + 1 > cap) return -1;
	if (n && read_full(o, (uint8_t *)buf, n, deadline)) return -1;
	buf[n] = 0;
	*seq = (unsigned)h[1] << 8 | h[2];
	*type = h[5];
	*len = n;
	return 0;
}

static void ot_close(struct ot *o)
{
	if (o->ssl) { SSL_shutdown(o->ssl); SSL_free(o->ssl); }
	if (o->fd >= 0) close(o->fd);
	OPENSSL_cleanse(o->key, sizeof o->key);
	psk_owner = NULL;
}

/* reply to requests the cloud sends us meanwhile (stock answers e.g. miIO.dyna_params with ["ok"]) */
static void answer_cloud(struct ot *o, unsigned seq, const char *json)
{
	cJSON *j = cJSON_Parse(json);
	cJSON *id = cJSON_GetObjectItem(j, "id");
	const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(j, "method"));
	if (m && cJSON_IsNumber(id)) {
		char r[128];
		int n = snprintf(r, sizeof r, "{\"id\":%.0f,\"result\":[\"ok\"]}", id->valuedouble);
		send_pkt(o, seq, T_REPLY, r, (size_t)n);
		fprintf(stderr, "ot: cloud request %s answered\n", m);
	}
	cJSON_Delete(j);
}

static int write_secret(const char *path, const char *text)
{
	char tmp[512];
	snprintf(tmp, sizeof tmp, "%s.new", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	size_t n = strlen(text);
	int ok = write(fd, text, n) == (ssize_t)n && write(fd, "\n", 1) == 1 && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}

int ot_renew(const struct config *cfg)
{
	struct config *id = config_load(config_get(cfg, "ot.identity", "/data/lx06/ot.id"));
	const char *did = config_get(id, "did", ""), *key = config_get(id, "key", "");
	const char *model = config_get(id, "model", "xiaomi.wifispeaker.lx06");
	const char *host = config_get(cfg, "ot.server", "ots.io.mi.com:443");
	struct ot o = { .fd = -1, .seq = 1 };
	SSL_CTX *ctx = NULL;
	int rc = -1;
	if (!*did || !*key || strlen(key) >= sizeof o.key || strlen(model) > 255) {
		fprintf(stderr, "ot: identity missing (did, key)\n");
		goto out;
	}
	if (!net_clock_set()) { fprintf(stderr, "ot: clock not set\n"); goto out; }
	snprintf(o.identity, sizeof o.identity, "DID=%s", did);
	o.key_len = strlen(key);
	memcpy(o.key, key, o.key_len);

	char hostbuf[256], port[16] = "443";
	snprintf(hostbuf, sizeof hostbuf, "%s", host);
	char *colon = strrchr(hostbuf, ':');
	if (colon) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; }
	if ((o.fd = net_connect_tcp(hostbuf, port, 5000)) < 0) { fprintf(stderr, "ot: cannot reach %s\n", host); goto out; }
	struct timeval tv = { .tv_sec = 5 };
	setsockopt(o.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(o.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

	if (!(ctx = SSL_CTX_new(TLS_client_method()))) goto out;
	SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
	SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION);	/* PSK suites as the stock client offers them */
	if (!SSL_CTX_set_cipher_list(ctx, "PSK-AES128-GCM-SHA256:PSK-AES128-CBC-SHA256")) goto out;
	SSL_CTX_set_psk_client_callback(ctx, psk_cb);
	psk_owner = &o;
	if (!(o.ssl = SSL_new(ctx)) || !SSL_set_fd(o.ssl, o.fd)) goto out;
	if (SSL_connect(o.ssl) != 1) {
		unsigned long e = ERR_get_error();
		fprintf(stderr, "ot: TLS-PSK handshake failed (%s)\n", e ? ERR_reason_error_string(e) : "closed");
		goto out;
	}
	net_nonblock(o.fd, 1);

	long long deadline = now_ms() + OT_TIMEOUT_MS;
	char buf[4097];
	size_t len;
	unsigned seq;
	int type;

	/* sync: our time in ms, big endian, + 8 zero bytes */
	struct timespec rt;
	clock_gettime(CLOCK_REALTIME, &rt);
	uint64_t ms = (uint64_t)rt.tv_sec * 1000 + (uint64_t)rt.tv_nsec / 1000000;
	uint8_t sync[16] = { 0 };
	for (int i = 0; i < 8; i++) sync[i] = (uint8_t)(ms >> (56 - 8 * i));
	if (send_pkt(&o, o.seq++, T_SYNC, sync, sizeof sync)) goto out;
	do {
		if (recv_pkt(&o, &seq, &type, buf, sizeof buf, &len, deadline)) { fprintf(stderr, "ot: no sync ack\n"); goto out; }
	} while (type != T_SYNC_ACK);

	uint8_t login[256];
	login[0] = (uint8_t)strlen(model);
	memcpy(login + 1, model, login[0]);
	if (send_pkt(&o, o.seq++, T_LOGIN, login, 1 + (size_t)login[0])) goto out;
	do {
		if (recv_pkt(&o, &seq, &type, buf, sizeof buf, &len, deadline)) { fprintf(stderr, "ot: no login ack\n"); goto out; }
	} while (type != T_LOGIN_ACK);
	if (!(len == 1 && buf[0] == 0)) {
		fprintf(stderr, "ot: login refused (%.*s)\n", (int)(len > 200 ? 200 : len), len > 1 ? buf : "?");
		goto out;
	}
	fprintf(stderr, "ot: logged in\n");

	int req_id = 5000 + (int)(ms % 1000);
	char req[128];
	int n = snprintf(req, sizeof req, "{\"id\":%d,\"method\":\"_sync.voicectrl_start\",\"params\":{}}", req_id);
	if (send_pkt(&o, o.seq++, T_REQ, req, (size_t)n)) goto out;
	for (;;) {
		if (recv_pkt(&o, &seq, &type, buf, sizeof buf, &len, deadline)) { fprintf(stderr, "ot: no token reply\n"); goto out; }
		if (type == T_KPLV_ACK || type == T_SYNC_ACK) continue;
		if (type != T_REQ && type != T_REPLY) continue;
		cJSON *j = cJSON_Parse(buf);
		cJSON *jid = cJSON_GetObjectItem(j, "id");
		if (cJSON_GetObjectItem(j, "method")) { cJSON_Delete(j); answer_cloud(&o, seq, buf); continue; }
		if (!cJSON_IsNumber(jid) || (int)jid->valuedouble != req_id) { cJSON_Delete(j); continue; }
		cJSON *res = cJSON_GetObjectItem(j, "result");
		const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(res, "sessionid"));
		const char *tok = cJSON_GetStringValue(cJSON_GetObjectItem(res, "token"));
		cJSON *exp = cJSON_GetObjectItem(res, "expire");
		if (!sid || !tok || !cJSON_IsNumber(exp)) {
			cJSON *err = cJSON_GetObjectItem(j, "error");
			char *e = err ? cJSON_PrintUnformatted(err) : NULL;
			fprintf(stderr, "ot: _sync.voicectrl_start failed: %s\n", e ? e : "no sessionid/token");
			free(e);
			cJSON_Delete(j);
			goto out;
		}
		char times[64];
		snprintf(times, sizeof times, "%lld %.0f", (long long)rt.tv_sec, exp->valuedouble);
		if (write_secret(config_get(cfg, "aivs.token_file", "/data/lx06/miio_token"), tok) ||
		    write_secret(config_get(cfg, "aivs.session_file", "/data/lx06/miio_sessionid"), sid) ||
		    write_secret(config_get(cfg, "ot.time_file", "/data/lx06/miio_token_time"), times)) {
			fprintf(stderr, "ot: cannot store the token\n");
		} else {
			fprintf(stderr, "ot: token renewed, valid %.0f s\n", exp->valuedouble);
			rc = 0;
		}
		cJSON_Delete(j);
		break;
	}
out:
	ot_close(&o);
	if (ctx) SSL_CTX_free(ctx);
	config_free(id);
	return rc;
}

/* seconds until the token should be renewed: half its lifetime after issue, as the stock miio_helper */
long ot_renew_in(const struct config *cfg)
{
	FILE *f = fopen(config_get(cfg, "ot.time_file", "/data/lx06/miio_token_time"), "r");
	long long issued = 0;
	double life = 0;
	if (f) {
		if (fscanf(f, "%lld %lf", &issued, &life) != 2) issued = 0;
		fclose(f);
	}
	if (!issued || life <= 0) return 0;
	long long due = issued + (long long)(life / 2);
	long long left = due - (long long)time(NULL);
	return left < 0 ? 0 : (long)left;
}
