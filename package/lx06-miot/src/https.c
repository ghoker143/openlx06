/* Minimal blocking HTTPS client for the few mina REST calls (device registration, bind, broker list). */
#include "https.h"
#include "net.h"
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"
#define MAX_RESPONSE (256 * 1024)

static int write_all(SSL *s, const char *p, size_t n)
{
	while (n) {
		int r = SSL_write(s, p, n > 65536 ? 65536 : (int)n);
		if (r <= 0) return -1;
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

/* decodes a chunked body in place; returns the new length or -1 */
static long unchunk(char *b, size_t n)
{
	size_t in = 0, out = 0;
	for (;;) {
		char *end;
		if (in >= n) return -1;
		unsigned long len = strtoul(b + in, &end, 16);
		char *eol = memchr(b + in, '\n', n - in);
		if (end == b + in || !eol) return -1;
		in = (size_t)(eol - b) + 1;
		if (!len) return (long)out;
		if (len > n - in) return -1;
		memmove(b + out, b + in, len);
		out += len;
		in += len;
		if (in < n && b[in] == '\r') in++;
		if (in < n && b[in] == '\n') in++;
	}
}

int https_request(const char *method, const char *url, const char *body, const char *user_agent, const char *cookie, char **resp,
		  int timeout_ms)
{
	*resp = NULL;
	if (strncmp(url, "https://", 8)) return -1;
	url += 8;
	char host[256], port[8] = "443";
	const char *slash = strchr(url, '/'), *path = slash ? slash : "/";
	size_t hl = slash ? (size_t)(slash - url) : strlen(url);
	if (!hl || hl >= sizeof host) return -1;
	memcpy(host, url, hl);
	host[hl] = 0;
	char *colon = strchr(host, ':');
	if (colon) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; }

	int fd = net_connect_tcp(host, port, timeout_ms), status = -1;
	if (fd < 0) return -1;
	struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
	SSL *s = NULL;
	char *buf = NULL;
	if (!ctx) goto out;
	SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
	if (access(CA_BUNDLE, R_OK) ? !SSL_CTX_set_default_verify_paths(ctx)
				    : !SSL_CTX_load_verify_locations(ctx, CA_BUNDLE, NULL))
		goto out;
	if (!(s = SSL_new(ctx))) goto out;
	SSL_set_tlsext_host_name(s, host);
	SSL_set1_host(s, host);
	SSL_set_fd(s, fd);
	if (SSL_connect(s) != 1) {
		long v = SSL_get_verify_result(s);
		fprintf(stderr, "https: TLS handshake with %s failed%s%s\n", host, v != X509_V_OK ? ": " : "",
			v != X509_V_OK ? X509_verify_cert_error_string(v) : "");
		goto out;
	}

	size_t bl = body ? strlen(body) : 0;
	char head[6144];	/* mina_places: a long query and cookie */
	int hn = snprintf(head, sizeof head,
			  "%s %s HTTP/1.1\r\nHost: %s\r\n%s%s%sAccept: */*\r\nConnection: close\r\n", method, path, host,
			  user_agent ? "User-Agent: " : "", user_agent ? user_agent : "", user_agent ? "\r\n" : "");
	if (hn < 0 || (size_t)hn >= sizeof head) goto out;
	if (cookie) {
		if (strpbrk(cookie, "\r\n")) goto out;
		int m = snprintf(head + hn, sizeof head - (size_t)hn, "Cookie: %s\r\n", cookie);
		if (m < 0 || (size_t)m >= sizeof head - (size_t)hn) goto out;
		hn += m;
	}
	if (body) {
		int m = snprintf(head + hn, sizeof head - (size_t)hn,
				 "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\n", bl);
		if (m < 0 || (size_t)m >= sizeof head - (size_t)hn) goto out;
		hn += m;
	}
	if ((size_t)hn + 2 >= sizeof head) goto out;
	memcpy(head + hn, "\r\n", 3);
	hn += 2;
	if (write_all(s, head, (size_t)hn) || (body && write_all(s, body, bl))) goto out;

	size_t n = 0, cap = 8192;
	if (!(buf = malloc(cap + 1))) goto out;
	for (;;) {
		if (n == cap) {
			if (cap >= MAX_RESPONSE) goto out;
			char *nb = realloc(buf, cap * 2 + 1);
			if (!nb) goto out;
			buf = nb;
			cap *= 2;
		}
		int r = SSL_read(s, buf + n, (int)(cap - n));
		if (r <= 0) break;
		n += (size_t)r;
	}
	buf[n] = 0;
	char *hend = strstr(buf, "\r\n\r\n");
	if (!hend || sscanf(buf, "HTTP/%*s %d", &status) != 1) { status = -1; goto out; }
	*hend = 0;
	char *bd = hend + 4;
	size_t bdl = n - (size_t)(bd - buf);
	int chunked = 0;
	for (char *l = strstr(buf, "\r\n"); l; l = strstr(l + 2, "\r\n"))
		if (!strncasecmp(l + 2, "transfer-encoding:", 18) && strstr(l + 2, "chunked")) chunked = 1;
	if (chunked) {
		long u = unchunk(bd, bdl);
		if (u < 0) { status = -1; goto out; }
		bdl = (size_t)u;
	}
	memmove(buf, bd, bdl);
	buf[bdl] = 0;
	*resp = buf;
	buf = NULL;
out:
	free(buf);
	if (s) { SSL_shutdown(s); SSL_free(s); }
	if (ctx) SSL_CTX_free(ctx);
	close(fd);
	return *resp ? status : -1;
}
