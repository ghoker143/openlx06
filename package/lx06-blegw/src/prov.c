/* Mijia secure Mesh provisioning over GATT, see prov.h. */
#define _GNU_SOURCE
#include "prov.h"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ATT_MS 5000
#define CONNECT_MS 15000
#define TOTAL_MS 120000
#define RESULT_MS 10000
#define CLOUD_TRIES 3

#define UUID_VERSION 0x0004
#define UUID_CTRL 0x0010
#define UUID_AUTH 0x0016

static void finish(struct prov *p, int ok, const char *why)
{
	p->state = P_FINISHED;
	p->ok = ok;
	if (!ok && !p->error) p->error = why;
}

static void cloud_done(struct prov *p, int result);

/* after the cloud bound a did, a failure is reported back to it once (stock does the same) */
static void fail(struct prov *p, const char *why)
{
	if (p->state == P_FINISHED) return;
	if (!p->error) p->error = why;
	fprintf(stderr, "blegw: provisioning failed: %s\n", why);
	if (p->state < P_DONE) p->ops.close(p->ops.ctx);
	if (p->did[0] && p->state < P_DONE) {
		p->tries = CLOUD_TRIES - 1;	/* one attempt */
		cloud_done(p, 1);
		return;
	}
	finish(p, 0, why);
}

static void put16(uint8_t *b, unsigned v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static unsigned get16(const uint8_t *b) { return b[0] | b[1] << 8; }

static void hex(char *out, const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
	out[2 * n] = 0;
}

static int unhex(const char *s, uint8_t *out, size_t n)
{
	if (!s || strlen(s) != 2 * n) return -1;
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
		out[i] = (uint8_t)v;
	}
	return 0;
}

static char *b64(const uint8_t *b, size_t n)
{
	char *s = malloc(4 * ((n + 2) / 3) + 1);
	if (!s) return NULL;
	EVP_EncodeBlock((unsigned char *)s, b, (int)n);
	for (char *c = s; *c; c++)	/* the cloud wants the URL-safe alphabet (stock FUN_00080eac), padded */
		if (*c == '+') *c = '-';
		else if (*c == '/') *c = '_';
	return s;
}

/* base64, URL-safe or standard; length or -1 */
static int unb64(const char *in, uint8_t *out, size_t cap)
{
	if (!in) return -1;
	size_t n = strlen(in);
	if (!n || n % 4 || n / 4 * 3 > cap + 2) return -1;
	char *s = strdup(in);
	uint8_t *tmp = malloc(n / 4 * 3);
	if (!tmp || !s) { free(tmp); free(s); return -1; }
	for (char *c = s; *c; c++)
		if (*c == '-') *c = '+';
		else if (*c == '_') *c = '/';
	int k = EVP_DecodeBlock(tmp, (const unsigned char *)s, (int)n);
	if (k >= 0) {
		if (in[n - 1] == '=') k--;
		if (in[n - 2] == '=') k--;
	}
	free(s);
	if (k < 0 || (size_t)k > cap) { free(tmp); return -1; }
	memcpy(out, tmp, (size_t)k);
	free(tmp);
	return k;
}

static const cJSON *unwrap(const cJSON *r)
{
	const cJSON *inner = cJSON_GetObjectItem(r, "result");
	return cJSON_IsObject(inner) ? inner : r;
}

/* ---- ATT client ---- */

static int att(struct prov *p, const uint8_t *pdu, size_t n)
{
	return p->ops.att(p->ops.ctx, pdu, n);
}

static void request(struct prov *p, const uint8_t *pdu, size_t n, long long now)
{
	p->pending_req = pdu[0];
	p->deadline = now + ATT_MS;
	if (att(p, pdu, n)) fail(p, "ATT send");
}

static void find_info(struct prov *p, long long now)
{
	uint8_t q[5] = { 0x04 };
	put16(q + 1, p->find_next);
	put16(q + 3, p->svc_end);
	request(p, q, 5, now);
}

static void write_req(struct prov *p, uint16_t h, const uint8_t *v, size_t n, long long now)
{
	uint8_t q[23] = { 0x12 };
	put16(q + 1, h);
	memcpy(q + 3, v, n);
	request(p, q, 3 + n, now);
}

static int write_cmd(struct prov *p, uint16_t h, const uint8_t *v, size_t n)
{
	uint8_t q[23] = { 0x52 };
	if (n > 20) return -1;
	put16(q + 1, h);
	memcpy(q + 3, v, n);
	return att(p, q, 3 + n);
}

static int control(struct prov *p, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	return write_cmd(p, p->h_ctrl, b, 4);
}

static int rdt_out(void *ctx, const uint8_t *f, size_t n)
{
	struct prov *p = ctx;
	return write_cmd(p, p->h_auth, f, n);
}

/* 16-bit UUID of a 128-bit one on the Bluetooth base, else 0xffff */
static unsigned uuid16_of(const uint8_t *u)
{
	static const uint8_t base[12] = { 0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00 };
	if (memcmp(u, base, 12) || u[14] || u[15]) return 0xffff;
	return get16(u + 12);
}

static void found(struct prov *p, uint16_t h, unsigned uuid)
{
	if (uuid >= 0x2800 && uuid <= 0x28ff) { p->last_char = 0; return; }
	if (uuid == 0x2902) {
		if (p->last_char && p->last_char == p->h_ctrl && !p->h_ctrl_cccd) p->h_ctrl_cccd = h;
		if (p->last_char && p->last_char == p->h_auth && !p->h_auth_cccd) p->h_auth_cccd = h;
		return;
	}
	if (uuid >= 0x2900 && uuid <= 0x29ff) return;
	p->last_char = h;
	if (uuid == UUID_VERSION && !p->h_ver) p->h_ver = h;
	if (uuid == UUID_CTRL && !p->h_ctrl) p->h_ctrl = h;
	if (uuid == UUID_AUTH && !p->h_auth) p->h_auth = h;
}

static void enable_auth(struct prov *p, long long now)
{
	p->state = P_CCCD_AUTH;
	write_req(p, p->h_auth_cccd, (const uint8_t[]){ 1, 0 }, 2, now);
}

static void chars_done(struct prov *p, long long now)
{
	if (!p->h_ctrl || !p->h_ctrl_cccd || !p->h_auth || !p->h_auth_cccd) { fail(p, "Mi service incomplete"); return; }
	if (p->h_ver) {
		uint8_t q[3] = { 0x0a };
		put16(q + 1, p->h_ver);
		p->state = P_VERSION;
		request(p, q, 3, now);
		return;
	}
	enable_auth(p, now);
}

/* the speaker as a GATT server: nothing to offer, but every request needs an answer */
static int server_request(struct prov *p, const uint8_t *pdu, size_t n)
{
	uint8_t op = pdu[0];
	if (op == 0x02 && n >= 3) {
		att(p, (const uint8_t[]){ 0x03, 23, 0 }, 3);
		return 1;
	}
	static const uint8_t reqs[] = { 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x16, 0x18, 0x20 };
	if (!memchr(reqs, op, sizeof reqs)) return 0;
	uint8_t e[5] = { 0x01, op, 0, 0, 0x06 };
	if (n >= 3 && op != 0x18) memcpy(e + 2, pdu + 1, 2);
	att(p, e, 5);
	return 1;
}

/* ---- the secure session ---- */

static void start_send(struct prov *p, int state, uint8_t type, const uint8_t *b, size_t n, long long now)
{
	p->state = state;
	if (rdt_send(&p->rdt, type, b, n, now)) fail(p, "transfer failed");
}

static void cloud_call(struct prov *p, long long now)
{
	(void)now;
	cJSON *q = cJSON_CreateObject();
	char *s;
	char h[2 * 64 + 1], mac[18];
	const uint8_t *m = p->mac;
	switch (p->state) {
	case P_AUTH: {
		uint8_t id[8];
		for (int i = 0; i < 8; i++) id[i] = p->devinfo[19 - i];
		cJSON_AddNumberToObject(q, "pdid", p->pid);
		s = b64(p->devinfo + 20, p->devinfo_len - 20);
		cJSON_AddStringToObject(q, "dev_mesh_pub", s ? s : "");
		free(s);
		s = b64(p->cert, p->cert_len);
		cJSON_AddStringToObject(q, "dev_cert", s ? s : "");
		free(s);
		hex(h, id, 8);
		cJSON_AddStringToObject(q, "manu_cert_id", h);
		hex(h, p->devinfo, 12);
		cJSON_AddStringToObject(q, "dev_info", h);
		cJSON_AddNumberToObject(q, "oob", 0);
		cJSON_AddStringToObject(q, "code", "");
		p->ops.cloud(p->ops.ctx, "_sync.ble_mesh_device_auth", q);
		return;
	}
	case P_BIND:
		snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
		cJSON_AddFalseToObject(q, "auth_only");
		cJSON_AddStringToObject(q, "did", p->did);
		cJSON_AddStringToObject(q, "token", "");
		cJSON_AddStringToObject(q, "mac", mac);
		cJSON_AddNumberToObject(q, "pdid", p->pid);
		s = b64(p->dev_sign, 64);
		cJSON_AddStringToObject(q, "sign", s ? s : "");
		free(s);
		p->ops.cloud(p->ops.ctx, "_sync.ble_mesh_device_bind", q);
		return;
	case P_DONE: {
		uint8_t d[32];
		cJSON_AddNumberToObject(q, "result", p->ok_result);
		cJSON_AddStringToObject(q, "did", p->did);
		cJSON_AddNumberToObject(q, "from", 0);
		hex(h, p->devkey, 16);
		cJSON_AddStringToObject(q, "device_key", h);
		SHA256(p->static_oob, 16, d);
		hex(h, d, 16);
		cJSON_AddStringToObject(q, "auth", h);
		p->ops.cloud(p->ops.ctx, "_sync.ble_mesh_provision_done", q);
		return;
	}
	case P_INFO:
		cJSON_AddStringToObject(q, "did", p->did);
		cJSON_AddStringToObject(q, "fw_ver", p->fw_ver);
		cJSON_AddStringToObject(q, "mcu_ver", "");
		cJSON_AddStringToObject(q, "hw_ver", "");
		cJSON_AddStringToObject(q, "sn", "");
		cJSON_AddStringToObject(q, "latitude", "");
		cJSON_AddStringToObject(q, "longitude", "");
		cJSON_AddStringToObject(q, "internetip", "");
		p->ops.cloud(p->ops.ctx, "_sync.ble_mesh_dev_info", q);
		return;
	}
	cJSON_Delete(q);
}

static void cloud_step(struct prov *p, int state, long long now)
{
	p->state = state;
	p->tries = 0;
	cloud_call(p, now);
}

static void cloud_done(struct prov *p, int result)
{
	p->ok_result = result;
	p->state = P_DONE;
	cloud_call(p, 0);
}

int prov_compose(const struct prov *p, uint8_t *out, size_t cap)
{
	uint8_t plain[69 + sizeof p->models];
	size_t n = 0;
	plain[n++] = 1; plain[n++] = 16;
	memcpy(plain + n, p->devkey, 16); n += 16;
	plain[n++] = 2; plain[n++] = 25;
	memcpy(plain + n, p->net.key, 16); n += 16;
	put16(plain + n, p->net.idx); n += 2;
	plain[n++] = p->net.flags;
	for (int i = 0; i < 4; i++) plain[n++] = (uint8_t)(p->net.iv >> (8 * i));
	put16(plain + n, p->unicast); n += 2;
	plain[n++] = 3; plain[n++] = 20;
	put16(plain + n, p->net.idx); n += 2;
	put16(plain + n, 0); n += 2;
	memcpy(plain + n, p->appkey, 16); n += 16;
	plain[n++] = 4; plain[n++] = (uint8_t)p->models_len;
	memcpy(plain + n, p->models, p->models_len); n += p->models_len;
	if (!p->models_len || n + 4 > cap) return -1;

	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int len = 0, ok = c &&
		EVP_EncryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) &&
		EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_IVLEN, 8, NULL) &&
		EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_TAG, 4, NULL) &&
		EVP_EncryptInit_ex(c, NULL, NULL, p->static_oob, p->static_oob) &&
		EVP_EncryptUpdate(c, NULL, &len, NULL, (int)n) &&
		EVP_EncryptUpdate(c, out, &len, plain, (int)n) &&
		EVP_EncryptFinal_ex(c, out + len, &len) &&
		EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_GET_TAG, 4, out + n);
	EVP_CIPHER_CTX_free(c);
	OPENSSL_cleanse(plain, sizeof plain);
	return ok ? (int)n + 4 : -1;
}

static void send_data(struct prov *p, long long now)
{
	uint8_t r[16], in[32], h[32];
	if (RAND_bytes(r, 16) != 1) { fail(p, "random"); return; }
	memcpy(in, r, 16);
	memcpy(in + 16, p->static_oob, 16);
	SHA256(in, 32, h);
	for (int i = 0; i < 16; i++) p->devkey[i] = h[i] ^ h[31 - i];
	OPENSSL_cleanse(in, sizeof in);
	OPENSSL_cleanse(h, sizeof h);
	uint8_t data[RDT_MAX];
	int n = prov_compose(p, data, sizeof data);
	if (n < 0) { fail(p, "provisioning data"); return; }
	if (control(p, 0x43)) { fail(p, "ATT send"); return; }
	start_send(p, P_SEND_DATA, 9, data, (size_t)n, now);
	OPENSSL_cleanse(data, sizeof data);
}

static int parse_auth(struct prov *p, const cJSON *r)
{
	r = unwrap(r);
	const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(r, "did"));
	int k;
	if (unb64(cJSON_GetStringValue(cJSON_GetObjectItem(r, "sign")), p->cloud_sign, 64) != 64 ||
	    unb64(cJSON_GetStringValue(cJSON_GetObjectItem(r, "pub")), p->cloud_pub, 64) != 64 ||
	    (k = unb64(cJSON_GetStringValue(cJSON_GetObjectItem(r, "server_cert")), p->server_cert,
		       sizeof p->server_cert)) <= 0 ||
	    !did || !did[0] || strlen(did) >= sizeof p->did) return -1;
	p->server_cert_len = (size_t)k;
	strcpy(p->did, did);
	return 0;
}

static int parse_bind(struct prov *p, const cJSON *r)
{
	r = unwrap(r);
	const cJSON *a = cJSON_GetObjectItem(r, "address"), *app = cJSON_GetObjectItem(r, "appkey"), *e;
	double addr = cJSON_IsNumber(a) ? a->valuedouble : cJSON_IsString(a) ? strtod(a->valuestring, NULL) : 0;
	if (unhex(cJSON_GetStringValue(cJSON_GetObjectItem(r, "static_oob")), p->static_oob, 16) ||
	    unhex(cJSON_GetStringValue(cJSON_GetObjectItem(app, "key")), p->appkey, 16) ||
	    addr < 1 || addr > 0x7fff) return -1;
	p->unicast = (uint16_t)addr;
	p->models_len = 0;
	cJSON_ArrayForEach(e, cJSON_GetObjectItem(r, "elements")) {
		const cJSON *num = cJSON_GetObjectItem(e, "num"), *id;
		if (!cJSON_IsNumber(num)) continue;
		cJSON_ArrayForEach(id, cJSON_GetObjectItem(e, "model_id")) {
			const char *s = cJSON_GetStringValue(id);
			char *end;
			if (!s || !*s) continue;
			unsigned long v = strtoul(s, &end, 16);
			if (*end) continue;
			if (p->models_len + 8 > sizeof p->models) return -1;
			uint8_t *m = p->models + p->models_len;
			put16(m, (unsigned)num->valueint);
			put16(m + 2, (unsigned)(v >> 16));
			put16(m + 4, (unsigned)(v & 0xffff));
			put16(m + 6, 0);
			p->models_len += 8;
		}
	}
	return p->models_len ? 0 : -1;
}

void prov_cloud(struct prov *p, const cJSON *result, const cJSON *error, long long now)
{
	if (p->state != P_AUTH && p->state != P_BIND && p->state != P_DONE && p->state != P_INFO) return;
	if (!result && !error && p->state != P_INFO && ++p->tries < CLOUD_TRIES) {
		cloud_call(p, now);
		return;
	}
	switch (p->state) {
	case P_AUTH:
		if (!result || parse_auth(p, result)) { fail(p, error ? "cloud refused the device" : "cloud auth"); return; }
		start_send(p, P_SEND_CERT, 7, p->server_cert, p->server_cert_len, now);
		return;
	case P_BIND:
		if (!result || parse_bind(p, result)) { fail(p, error ? "cloud refused the binding" : "cloud bind"); return; }
		send_data(p, now);
		return;
	case P_DONE:
		if (p->ok_result) { finish(p, 0, p->error); return; }
		if (!result) { finish(p, 0, "cloud did not confirm"); return; }
		if (p->fw_ver[0]) { cloud_step(p, P_INFO, now); return; }
		finish(p, 1, NULL);
		return;
	case P_INFO:
		finish(p, 1, NULL);
		return;
	}
}

static void rdt_finished(struct prov *p, long long now)
{
	const struct rdt *r = &p->rdt;
	switch (p->state) {
	case P_DEV_CERT:
		if (!r->len || r->len > sizeof p->cert) { fail(p, "device certificate"); return; }
		memcpy(p->cert, r->buf, r->len);
		p->cert_len = r->len;
		p->state = P_DEV_PUB;
		rdt_recv(&p->rdt, sizeof p->devinfo, now);
		return;
	case P_DEV_PUB:
		if (r->len <= 20 || r->len > sizeof p->devinfo) { fail(p, "device public key"); return; }
		memcpy(p->devinfo, r->buf, r->len);
		p->devinfo_len = r->len;
		fprintf(stderr, "blegw: device certificate %zu bytes, key record %zu bytes\n", p->cert_len, p->devinfo_len);
		cloud_step(p, P_AUTH, now);
		return;
	case P_SEND_CERT:
		start_send(p, P_SEND_PUB, 3, p->cloud_pub, 64, now);
		return;
	case P_SEND_PUB:
		start_send(p, P_SEND_SIGN, 8, p->cloud_sign, 64, now);
		return;
	case P_SEND_SIGN:
		p->state = P_DEV_SIGN;
		rdt_recv(&p->rdt, 64, now);
		return;
	case P_DEV_SIGN:
		if (r->len != 64) { fail(p, "device signature"); return; }
		memcpy(p->dev_sign, r->buf, 64);
		cloud_step(p, P_BIND, now);
		return;
	case P_SEND_DATA:
		p->state = P_RESULT;
		p->deadline = now + RESULT_MS;
		return;
	}
}

static void result(struct prov *p, uint8_t code, long long now)
{
	(void)now;
	p->ops.close(p->ops.ctx);
	if (code == 0x41) {
		p->provisioned = 1;
		fprintf(stderr, "blegw: device accepted the provisioning data\n");
		p->tries = 0;
		cloud_done(p, 0);
		return;
	}
	p->error = "device rejected the provisioning data";
	p->tries = CLOUD_TRIES - 1;
	cloud_done(p, 1);
}

static void notification(struct prov *p, uint16_t h, const uint8_t *v, size_t n, long long now)
{
	if (h == p->h_ctrl && n == 4 && (v[0] == 0x41 || v[0] == 0x42) &&
	    (p->state == P_SEND_DATA || p->state == P_RESULT)) {
		result(p, v[0], now);
		return;
	}
	if (h != p->h_auth) return;
	int r = rdt_input(&p->rdt, v, n, now);
	if (r < 0) fail(p, "transfer failed");
	else if (r > 0) rdt_finished(p, now);
}

static void response(struct prov *p, const uint8_t *pdu, size_t n, long long now)
{
	uint8_t op = pdu[0];
	if (op == 0x01) {
		if (n < 5 || pdu[1] != p->pending_req) return;
	} else if (op != p->pending_req + 1) return;
	int err = op == 0x01 ? pdu[4] : 0;
	p->pending_req = 0;
	switch (p->state) {
	case P_SERVICE:
		if (err || n < 5) { fail(p, "no Mi service"); return; }
		p->svc_start = (uint16_t)get16(pdu + 1);
		p->svc_end = (uint16_t)get16(pdu + 3);
		if (p->svc_end < p->svc_start) { fail(p, "no Mi service"); return; }
		p->state = P_CHARS;
		p->find_next = p->svc_start;
		find_info(p, now);
		return;
	case P_CHARS: {
		if (err) { chars_done(p, now); return; }
		if (n < 2 || (pdu[1] != 1 && pdu[1] != 2)) { fail(p, "bad discovery"); return; }
		size_t step = pdu[1] == 1 ? 4 : 18;
		unsigned last = 0;
		for (size_t i = 2; i + step <= n; i += step) {
			last = get16(pdu + i);
			found(p, (uint16_t)last, step == 4 ? get16(pdu + i + 2) : uuid16_of(pdu + i + 2));
		}
		if (!last || last >= p->svc_end) { chars_done(p, now); return; }
		p->find_next = (uint16_t)(last + 1);
		find_info(p, now);
		return;
	}
	case P_VERSION:
		if (!err) {
			size_t k = n - 1 < sizeof p->fw_ver - 1 ? n - 1 : sizeof p->fw_ver - 1, j = 0;
			for (size_t i = 0; i < k && pdu[1 + i]; i++)
				if (pdu[1 + i] >= 0x20 && pdu[1 + i] < 0x7f) p->fw_ver[j++] = (char)pdu[1 + i];
			p->fw_ver[j] = 0;
		}
		enable_auth(p, now);
		return;
	case P_CCCD_AUTH:
		if (err) { fail(p, "notifications refused"); return; }
		p->state = P_CCCD_CTRL;
		write_req(p, p->h_ctrl_cccd, (const uint8_t[]){ 1, 0 }, 2, now);
		return;
	case P_CCCD_CTRL:
		if (err) { fail(p, "notifications refused"); return; }
		p->state = P_DEV_CERT;
		rdt_recv(&p->rdt, sizeof p->cert, now);
		if (control(p, 0x40)) fail(p, "ATT send");
		return;
	}
}

void prov_att(struct prov *p, const uint8_t *pdu, size_t n, long long now)
{
	if (!n || p->state == P_FINISHED || p->state == P_CONNECT) return;
	uint8_t op = pdu[0];
	if ((op == 0x1b || op == 0x1d) && n >= 3) {
		if (op == 0x1d) att(p, (const uint8_t[]){ 0x1e }, 1);
		notification(p, (uint16_t)get16(pdu + 1), pdu + 3, n - 3, now);
		return;
	}
	if (server_request(p, pdu, n)) return;
	if (p->pending_req) response(p, pdu, n, now);
}

void prov_start(struct prov *p, const struct prov_ops *ops, const uint8_t mac[6], unsigned pid,
		const struct prov_net *net, long long now)
{
	memset(p, 0, sizeof *p);
	p->ops = *ops;
	memcpy(p->mac, mac, 6);
	p->pid = pid;
	p->net = *net;
	p->state = P_CONNECT;
	p->deadline = now + CONNECT_MS;
	p->until = now + TOTAL_MS;
	p->rdt.send = rdt_out;
	p->rdt.ctx = p;
}

void prov_connected(struct prov *p, long long now)
{
	if (p->state != P_CONNECT) return;
	uint8_t q[9] = { 0x06, 1, 0, 0xff, 0xff, 0x00, 0x28, 0x95, 0xfe };
	p->state = P_SERVICE;
	request(p, q, sizeof q, now);
}

void prov_disconnected(struct prov *p, long long now)
{
	(void)now;
	if (p->state >= P_DONE) return;
	/* a link loss while the cloud answers auth/bind still ends the session */
	fail(p, p->state == P_CONNECT ? "cannot connect" : "device disconnected");
}

int prov_tick(struct prov *p, long long now)
{
	if (p->state == P_FINISHED) return -1;
	if (now >= p->until) {
		fail(p, "timeout");
		if (p->state == P_FINISHED) return -1;
		p->until = now + 15000;	/* the last provision_done report */
	}
	int t = (int)(p->until - now);
	switch (p->state) {
	case P_CONNECT:
	case P_SERVICE: case P_CHARS: case P_VERSION: case P_CCCD_AUTH: case P_CCCD_CTRL:
	case P_RESULT:
		if (now >= p->deadline) {
			fail(p, p->state == P_CONNECT ? "cannot connect" : p->state == P_RESULT ? "no result" :
				"no ATT response");
			return p->state == P_FINISHED ? -1 : 1000;
		}
		if (p->deadline - now < t) t = (int)(p->deadline - now);
		break;
	case P_DEV_CERT: case P_DEV_PUB: case P_SEND_CERT: case P_SEND_PUB: case P_SEND_SIGN: case P_DEV_SIGN:
	case P_SEND_DATA: {
		int r = rdt_tick(&p->rdt, now);
		if (r < 0) { fail(p, "transfer failed"); return p->state == P_FINISHED ? -1 : 1000; }
		if (r < t) t = r;
		break;
	}
	}
	return t < 0 ? 0 : t;
}
