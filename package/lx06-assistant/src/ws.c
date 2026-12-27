#define _GNU_SOURCE
#include "ws.h"
#include <errno.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "net.h"

#define MAX_MSG (4 << 20)
#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"

struct ws {
	int fd;
	SSL_CTX *ctx;
	SSL *ssl;
	uint8_t *rbuf;		/* raw bytes not yet parsed */
	size_t rlen, rcap;
	uint8_t *msg;		/* fragmented message being assembled */
	size_t mlen;
	int mtype;
};

/* ---- transport ---- */

static int wait_fd(int fd, short ev, int ms)
{
	struct pollfd p = { .fd = fd, .events = ev };
	return poll(&p, 1, ms) == 1 ? 0 : -1;
}

/* returns bytes, 0 when nothing is available (non-blocking), -1 on EOF/error */
static ssize_t t_read(struct ws *w, void *buf, size_t n)
{
	if (w->ssl) {
		int r = SSL_read(w->ssl, buf, (int)n);
		if (r > 0) return r;
		int e = SSL_get_error(w->ssl, r);
		if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return 0;
		return -1;
	}
	ssize_t r = read(w->fd, buf, n);
	if (r > 0) return r;
	if (r < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
	return -1;
}

static int t_write(struct ws *w, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	while (n) {
		if (w->ssl) {
			int r = SSL_write(w->ssl, p, (int)n);
			if (r > 0) { p += r; n -= r; continue; }
			int e = SSL_get_error(w->ssl, r);
			if (e == SSL_ERROR_WANT_WRITE && !wait_fd(w->fd, POLLOUT, 5000)) continue;
			if (e == SSL_ERROR_WANT_READ && !wait_fd(w->fd, POLLIN, 5000)) continue;
			return -1;
		}
		if (net_write_all(w->fd, p, n)) return -1;
		break;
	}
	return 0;
}

static int b64(const uint8_t *in, int n, char *out)
{
	return EVP_EncodeBlock((unsigned char *)out, in, n);
}

/* ---- connect ---- */

int ws_last_status;

struct ws *ws_connect(const char *url, const struct ws_header *headers, const char *ca_file, int timeout_ms)
{
	ws_last_status = 0;
	int tls;
	if (!strncmp(url, "wss://", 6)) { tls = 1; url += 6; }
	else if (!strncmp(url, "ws://", 5)) { tls = 0; url += 5; }
	else { fprintf(stderr, "ws: bad url\n"); return NULL; }
	char host[256], port[8], path[512];
	const char *slash = strchr(url, '/');
	size_t hl = slash ? (size_t)(slash - url) : strlen(url);
	if (hl >= sizeof host) return NULL;
	memcpy(host, url, hl);
	host[hl] = 0;
	snprintf(path, sizeof path, "%s", slash ? slash : "/");
	char *colon = strrchr(host, ':');
	if (colon && !strchr(colon, ']')) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; }
	else snprintf(port, sizeof port, "%s", tls ? "443" : "80");

	struct ws *w = calloc(1, sizeof *w);
	if (!w) return NULL;
	w->fd = net_connect_tcp(host, port, timeout_ms);
	if (w->fd < 0) { fprintf(stderr, "ws: cannot connect to %s:%s\n", host, port); free(w); return NULL; }
	struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000 };
	setsockopt(w->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(w->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

	if (tls) {
		w->ctx = SSL_CTX_new(TLS_client_method());
		if (!w->ctx) goto fail;
		SSL_CTX_set_min_proto_version(w->ctx, TLS1_2_VERSION);
		SSL_CTX_set_verify(w->ctx, SSL_VERIFY_PEER, NULL);
		/* the image keeps only the bundle (board/lx06/post-build.sh), not the hashed per-CA files */
		if (!ca_file || !*ca_file) ca_file = access(CA_BUNDLE, R_OK) ? NULL : CA_BUNDLE;
		if (ca_file ? !SSL_CTX_load_verify_locations(w->ctx, ca_file, NULL)
			    : !SSL_CTX_set_default_verify_paths(w->ctx)) {
			fprintf(stderr, "ws: no CA certificates\n");
			goto fail;
		}
		w->ssl = SSL_new(w->ctx);
		if (!w->ssl) goto fail;
		SSL_set_tlsext_host_name(w->ssl, host);
		SSL_set1_host(w->ssl, host);
		SSL_set_fd(w->ssl, w->fd);
		if (SSL_connect(w->ssl) != 1) {
			long v = SSL_get_verify_result(w->ssl);
			fprintf(stderr, "ws: TLS handshake with %s failed%s%s\n", host, v != X509_V_OK ? ": " : "",
				v != X509_V_OK ? X509_verify_cert_error_string(v) : "");
			goto fail;
		}
	}

	uint8_t nonce[16];
	char key[32], req[4096];
	RAND_bytes(nonce, sizeof nonce);
	b64(nonce, sizeof nonce, key);
	int n = snprintf(req, sizeof req,
			 "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
			 "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n", path, host, key);
	for (const struct ws_header *h = headers; h && h->name; h++)
		n += snprintf(req + n, sizeof req - n, "%s: %s\r\n", h->name, h->value);
	n += snprintf(req + n, sizeof req - n, "\r\n");
	if (n >= (int)sizeof req || t_write(w, req, n)) goto fail;

	/* response headers (blocking, bounded by SO_RCVTIMEO) */
	char resp[4096];
	size_t rl = 0;
	char *end = NULL;
	while (!end) {
		if (rl == sizeof resp - 1) goto fail;
		ssize_t r = w->ssl ? SSL_read(w->ssl, resp + rl, (int)(sizeof resp - 1 - rl)) : read(w->fd, resp + rl, sizeof resp - 1 - rl);
		if (r <= 0) { fprintf(stderr, "ws: no handshake response\n"); goto fail; }
		rl += r;
		resp[rl] = 0;
		end = strstr(resp, "\r\n\r\n");
	}
	if (strncmp(resp, "HTTP/1.1 101", 12)) {
		char *eol = strchr(resp, '\r');
		if (eol) *eol = 0;
		fprintf(stderr, "ws: upgrade refused: %s\n", resp);
		if (sscanf(resp, "HTTP/%*s %d", &ws_last_status) != 1) ws_last_status = 0;
		goto fail;
	}
	/* Sec-WebSocket-Accept = b64(sha1(key + GUID)) */
	char acc_in[96], acc[32];
	uint8_t sha[20];
	snprintf(acc_in, sizeof acc_in, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
	EVP_Digest(acc_in, strlen(acc_in), sha, NULL, EVP_sha1(), NULL);
	b64(sha, sizeof sha, acc);
	int ok = 0;
	for (char *l = strstr(resp, "\r\n"); l && l < end; l = strstr(l + 2, "\r\n"))
		if (!strncasecmp(l + 2, "Sec-WebSocket-Accept:", 21)) {
			char *v = l + 23;
			while (*v == ' ') v++;
			ok = !strncmp(v, acc, strlen(acc));
		}
	if (!ok) { fprintf(stderr, "ws: bad Sec-WebSocket-Accept\n"); goto fail; }
	/* keep bytes that followed the headers */
	size_t extra = rl - (end + 4 - resp);
	if (extra) {
		w->rcap = extra + 65536;
		if (!(w->rbuf = malloc(w->rcap))) goto fail;
		memcpy(w->rbuf, end + 4, extra);
		w->rlen = extra;
	}
	net_nonblock(w->fd, 1);
	return w;
fail:
	ws_close(w);
	return NULL;
}

void ws_close(struct ws *w)
{
	if (!w) return;
	if (w->ssl) { SSL_shutdown(w->ssl); SSL_free(w->ssl); }
	if (w->ctx) SSL_CTX_free(w->ctx);
	if (w->fd >= 0) close(w->fd);
	free(w->rbuf);
	free(w->msg);
	free(w);
}

int ws_fd(const struct ws *w) { return w->fd; }

/* ---- frames ---- */

static int send_frame(struct ws *w, int op, const void *data, size_t len)
{
	uint8_t h[14], mask[4];
	size_t hl = 0;
	h[hl++] = 0x80 | op;
	if (len < 126) h[hl++] = 0x80 | len;
	else if (len < 65536) { h[hl++] = 0x80 | 126; h[hl++] = len >> 8; h[hl++] = len; }
	else { h[hl++] = 0x80 | 127; for (int i = 7; i >= 0; i--) h[hl++] = (uint64_t)len >> (8 * i); }
	RAND_bytes(mask, 4);
	memcpy(h + hl, mask, 4);
	hl += 4;
	uint8_t *f = malloc(hl + len);
	if (!f) return -1;
	memcpy(f, h, hl);
	const uint8_t *s = data;
	for (size_t i = 0; i < len; i++) f[hl + i] = s[i] ^ mask[i & 3];
	int r = t_write(w, f, hl + len);
	free(f);
	return r;
}

int ws_send(struct ws *w, int type, const void *data, size_t len)
{
	return send_frame(w, type == WS_TEXT ? 1 : 2, data, len);
}

int ws_ping(struct ws *w) { return send_frame(w, 9, NULL, 0); }

int ws_read(struct ws *w, void (*on_msg)(void *, int, const uint8_t *, size_t), void *ctx)
{
	for (;;) {	/* drain the socket (and the TLS buffer, which poll() does not see) */
		if (w->rcap - w->rlen < 16384) {
			size_t nc = w->rcap ? w->rcap * 2 : 65536;
			if (nc > MAX_MSG * 2) return -1;
			uint8_t *nb = realloc(w->rbuf, nc);
			if (!nb) return -1;
			w->rbuf = nb;
			w->rcap = nc;
		}
		ssize_t r = t_read(w, w->rbuf + w->rlen, w->rcap - w->rlen);
		if (r < 0) return -1;
		if (r == 0) break;
		w->rlen += r;
	}
	size_t off = 0;
	for (;;) {
		uint8_t *p = w->rbuf + off;
		size_t avail = w->rlen - off;
		if (avail < 2) break;
		int fin = p[0] & 0x80, op = p[0] & 0x0f, masked = p[1] & 0x80;
		uint64_t len = p[1] & 0x7f;
		size_t hl = 2;
		if (len == 126) { if (avail < 4) break; len = (uint64_t)p[2] << 8 | p[3]; hl = 4; }
		else if (len == 127) {
			if (avail < 10) break;
			len = 0;
			for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i];
			hl = 10;
		}
		if (masked) hl += 4;
		if (len > MAX_MSG) return -1;
		if (avail < hl + len) break;
		uint8_t *d = p + hl;
		if (masked) for (uint64_t i = 0; i < len; i++) d[i] ^= p[hl - 4 + (i & 3)];
		off += hl + len;
		if (op == 8) return -1;					/* close */
		if (op == 9) { send_frame(w, 10, d, len); continue; }	/* ping -> pong */
		if (op == 10) continue;
		if (op == 1 || op == 2) {
			if (fin && !w->mlen) { on_msg(ctx, op, d, len); continue; }
			w->mtype = op;
			w->mlen = 0;
		} else if (op != 0) {
			return -1;
		}
		uint8_t *nm = realloc(w->msg, w->mlen + len + 1);
		if (!nm || w->mlen + len > MAX_MSG) return -1;
		w->msg = nm;
		memcpy(w->msg + w->mlen, d, len);
		w->mlen += len;
		if (fin) { on_msg(ctx, w->mtype, w->msg, w->mlen); w->mlen = 0; }
	}
	memmove(w->rbuf, w->rbuf + off, w->rlen - off);
	w->rlen -= off;
	return 0;
}
