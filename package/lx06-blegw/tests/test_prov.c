/* Mi secure Mesh provisioning (prov.c) and RDT (rdt.c) against an in-memory device and cloud. */
#include "../src/prov.h"
#include "../src/rdt.h"
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ---- packet queues ---- */
struct pkt { uint8_t b[64]; size_t n; };
struct queue { struct pkt p[512]; int head, tail; };
static void push(struct queue *q, const uint8_t *b, size_t n)
{
	if (n > 64 || q->tail == 512) { fprintf(stderr, "queue overflow\n"); exit(1); }
	memcpy(q->p[q->tail].b, b, n);
	q->p[q->tail++].n = n;
}
static int pop(struct queue *q, struct pkt *out)
{
	if (q->head == q->tail) { q->head = q->tail = 0; return 0; }
	*out = q->p[q->head++];
	return 1;
}

/* ---- RDT wire format ---- */
static struct queue wire;
static int wire_send(void *ctx, const uint8_t *f, size_t n) { (void)ctx; push(&wire, f, n); return 0; }
static int wire_is(const uint8_t *b, size_t n)
{
	struct pkt p;
	if (!pop(&wire, &p)) return 0;
	return p.n == n && !memcmp(p.b, b, n);
}

static void test_rdt_format(void)
{
	struct rdt r = { .send = wire_send };
	long long t = 1000;
	/* single packet in */
	rdt_recv(&r, 64, t);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 2, 5, 0xaa, 0xbb}, 6, t) == 1 && r.len == 2 && r.type == 5 && r.buf[1] == 0xbb);
	CHECK(wire_is((uint8_t[]){0, 0, 3, 0}, 4));
	/* segmented in: ready, then success */
	rdt_recv(&r, 64, t);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 0, 1, 2, 0}, 6, t) == 0);
	CHECK(wire_is((uint8_t[]){0, 0, 1, 1}, 4));
	uint8_t f1[20] = {1, 0}, f2[5] = {2, 0, 7, 8, 9};
	for (int i = 0; i < 18; i++) f1[2 + i] = (uint8_t)i;
	CHECK(rdt_input(&r, f2, 5, t) == 0);	/* last first: frame 1 missing */
	CHECK(wire_is((uint8_t[]){0, 0, 1, 5, 1, 0}, 6));
	CHECK(rdt_input(&r, f1, 20, t) == 1 && r.len == 21 && r.buf[17] == 17 && r.buf[20] == 9);
	CHECK(wire_is((uint8_t[]){0, 0, 1, 0}, 4));
	/* the last frame never comes: after a gap the receiver asks for 2 and 3 */
	rdt_recv(&r, 64, t);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 0, 1, 3, 0}, 6, t) == 0 && wire_is((uint8_t[]){0, 0, 1, 1}, 4));
	CHECK(rdt_input(&r, f1, 20, t) == 0);
	CHECK(rdt_tick(&r, t + 100) > 0 && !wire_is(NULL, 0));
	CHECK(rdt_tick(&r, t + 700) > 0 && wire_is((uint8_t[]){0, 0, 1, 5, 2, 0, 3, 0}, 8));
	/* too big for the buffer: busy */
	rdt_recv(&r, 20, t);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 0, 1, 3, 0}, 6, t) == -1);
	CHECK(wire_is((uint8_t[]){0, 0, 1, 2}, 4));
	/* single packet out */
	CHECK(!rdt_send(&r, 3, (uint8_t[]){1, 2, 3}, 3, t));
	CHECK(wire_is((uint8_t[]){0, 0, 2, 3, 1, 2, 3}, 7));
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 3, 0}, 4, t) == 1);
	/* segmented out with a lost frame */
	uint8_t big[40];
	for (int i = 0; i < 40; i++) big[i] = (uint8_t)(0x40 + i);
	CHECK(!rdt_send(&r, 7, big, 40, t));
	CHECK(wire_is((uint8_t[]){0, 0, 0, 7, 3, 0}, 6));
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 1, 1}, 4, t) == 0);
	struct pkt p;
	CHECK(pop(&wire, &p) && p.n == 20 && p.b[0] == 1 && p.b[2] == 0x40);
	CHECK(pop(&wire, &p) && p.n == 20 && p.b[0] == 2 && p.b[2] == 0x40 + 18);
	CHECK(pop(&wire, &p) && p.n == 6 && p.b[0] == 3 && p.b[5] == 0x40 + 39);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 1, 5, 2, 0}, 6, t) == 0);
	CHECK(pop(&wire, &p) && p.n == 20 && p.b[0] == 2);
	CHECK(rdt_input(&r, (uint8_t[]){0, 0, 1, 0}, 4, t) == 1);
	/* no answer: timeout */
	CHECK(!rdt_send(&r, 7, big, 40, t));
	CHECK(rdt_tick(&r, t + 1000) > 0 && rdt_tick(&r, t + 4000) == -1);
	pop(&wire, &p);
}

/* ---- the device ---- */
enum { H_SVC = 1, H_VER = 3, H_CTRL = 5, H_CTRL_CCCD = 6, H_AUTH = 8, H_AUTH_CCCD = 9, H_OTHER = 11, H_END = 12 };
static const struct { uint16_t h, uuid; } TABLE[] = {
	{1, 0x2800}, {2, 0x2803}, {3, 0x0004}, {4, 0x2803}, {5, 0x0010}, {6, 0x2902}, {7, 0x2803}, {8, 0x0016},
	{9, 0x2902}, {10, 0x2803}, {11, 0x0019}, {12, 0x2902},
};

static const uint8_t STATIC_OOB[16] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
static const uint8_t NETKEY[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint8_t APPKEY[16] = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf};

static struct device {
	struct queue to_dev, to_gw;
	struct rdt rdt;
	int stage, cccd_auth, cccd_ctrl, closed, drop_frame, reject, mtu_req, silent;
	uint8_t cert[300], devinfo[84], server_cert[500], cloud_pub[64], cloud_sign[64], sign[64];
	uint8_t devkey[16], plain[256];
	size_t plain_len;
} D;

static int dev_rdt_send(void *ctx, const uint8_t *f, size_t n)
{
	(void)ctx;
	uint8_t pdu[64] = {0x1b, H_AUTH, 0};
	memcpy(pdu + 3, f, n);
	push(&D.to_gw, pdu, 3 + n);
	return 0;
}

static void dev_notify_ctrl(uint8_t code)
{
	push(&D.to_gw, (uint8_t[]){0x1b, H_CTRL, 0, code, 0, 0, 0}, 7);
}

static void dev_error(uint8_t op, uint16_t h, uint8_t code)
{
	push(&D.to_gw, (uint8_t[]){0x01, op, (uint8_t)h, (uint8_t)(h >> 8), code}, 5);
}

static int ccm_decrypt(const uint8_t *in, size_t n, uint8_t *out)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int len = 0, ok = c && n > 4 &&
		EVP_DecryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) &&
		EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_IVLEN, 8, NULL) &&
		EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_TAG, 4, (void *)(in + n - 4)) &&
		EVP_DecryptInit_ex(c, NULL, NULL, STATIC_OOB, STATIC_OOB) &&
		EVP_DecryptUpdate(c, NULL, &len, NULL, (int)n - 4) &&
		EVP_DecryptUpdate(c, out, &len, in, (int)n - 4) > 0;
	EVP_CIPHER_CTX_free(c);
	return ok ? (int)n - 4 : -1;
}

/* the device's next step after one of its transfers finished */
static void dev_rdt_done(long long t)
{
	struct rdt *r = &D.rdt;
	switch (D.stage) {
	case 1:	/* cert sent */
		D.stage = 2;
		rdt_send(r, 3, D.devinfo, sizeof D.devinfo, t);
		return;
	case 2:	/* pub sent: now the cloud's three */
		D.stage = 3;
		rdt_recv(r, sizeof D.server_cert, t);
		return;
	case 3:
		CHECK(r->type == 7 && r->len == sizeof D.server_cert && !memcmp(r->buf, D.server_cert, r->len));
		D.stage = 4;
		rdt_recv(r, 64, t);
		return;
	case 4:
		CHECK(r->type == 3 && r->len == 64 && !memcmp(r->buf, D.cloud_pub, 64));
		D.stage = 5;
		rdt_recv(r, 64, t);
		return;
	case 5:
		CHECK(r->type == 8 && r->len == 64 && !memcmp(r->buf, D.cloud_sign, 64));
		D.stage = 6;
		rdt_send(r, 1, D.sign, 64, t);
		return;
	case 6:	/* sign sent: wait for 0x43 */
		D.stage = 7;
		return;
	case 8: {
		CHECK(r->type == 9);
		int n = ccm_decrypt(r->buf, r->len, D.plain);
		CHECK(n > 0);
		D.plain_len = n > 0 ? (size_t)n : 0;
		if (n > 0) memcpy(D.devkey, D.plain + 2, 16);
		D.stage = 9;
		dev_notify_ctrl(D.reject ? 0x42 : 0x41);
		return;
	}
	}
}

static void dev_input(const uint8_t *p, size_t n, long long t)
{
	if (D.closed || D.silent) return;
	uint16_t h = n >= 3 ? (uint16_t)(p[1] | p[2] << 8) : 0;
	switch (p[0]) {
	case 0x06:	/* Find By Type Value: service FE95 at 1..12 */
		CHECK(n == 9 && p[5] == 0x00 && p[6] == 0x28 && p[7] == 0x95 && p[8] == 0xfe);
		push(&D.to_gw, (uint8_t[]){0x07, H_SVC, 0, H_END, 0}, 5);
		return;
	case 0x04: {	/* Find Information, five 16-bit pairs per response */
		uint16_t start = h, end = (uint16_t)(p[3] | p[4] << 8);
		uint8_t r[23] = {0x05, 1};
		size_t k = 2;
		for (size_t i = 0; i < sizeof TABLE / sizeof *TABLE && k + 4 <= 22; i++) {
			if (TABLE[i].h < start || TABLE[i].h > end) continue;
			r[k] = (uint8_t)TABLE[i].h; r[k + 1] = 0; r[k + 2] = (uint8_t)TABLE[i].uuid; r[k + 3] = (uint8_t)(TABLE[i].uuid >> 8);
			k += 4;
		}
		if (k == 2) dev_error(0x04, start, 0x0a);
		else push(&D.to_gw, r, k);
		if (!D.mtu_req) {	/* the device asks for an MTU once, in the middle of discovery */
			D.mtu_req = 1;
			push(&D.to_gw, (uint8_t[]){0x02, 0xf7, 0}, 3);
		}
		return;
	}
	case 0x03:	/* our MTU response to the device */
		CHECK(n == 3 && p[1] == 23);
		return;
	case 0x0a:
		if (h == H_VER) push(&D.to_gw, (uint8_t[]){0x0b, '1', '.', '0', '.', '3', '_', '0', '0', '0', '1'}, 11);
		else dev_error(0x0a, h, 0x02);
		return;
	case 0x12:
		CHECK(n == 5 && p[3] == 1 && p[4] == 0);
		if (h == H_AUTH_CCCD) D.cccd_auth = 1;
		else if (h == H_CTRL_CCCD) { CHECK(D.cccd_auth); D.cccd_ctrl = 1; }
		push(&D.to_gw, (uint8_t[]){0x13}, 1);
		return;
	case 0x52:
		if (h == H_CTRL && n == 7) {
			if (p[3] == 0x40) {
				CHECK(D.cccd_auth && D.cccd_ctrl && D.stage == 0);
				D.stage = 1;
				rdt_send(&D.rdt, 1, D.cert, sizeof D.cert, t);
			} else if (p[3] == 0x43) {
				CHECK(D.stage == 7);
				D.stage = 8;
				rdt_recv(&D.rdt, RDT_MAX, t);
			}
			return;
		}
		if (h == H_AUTH) {
			/* drop one data frame of the server certificate once */
			if (D.drop_frame && D.stage == 3 && n > 5 && (p[3] | p[4] << 8) == D.drop_frame) { D.drop_frame = 0; return; }
			if (rdt_input(&D.rdt, p + 3, n - 3, t) > 0) dev_rdt_done(t);
		}
		return;
	}
}

/* ---- the gateway side ---- */
static struct prov P;
static char cloud_method[64];
static cJSON *cloud_params;
static int cloud_calls, closes;

static int gw_att(void *ctx, const uint8_t *pdu, size_t n) { (void)ctx; push(&D.to_dev, pdu, n); return 0; }
static void gw_cloud(void *ctx, const char *method, cJSON *params)
{
	(void)ctx;
	snprintf(cloud_method, sizeof cloud_method, "%s", method);
	cJSON_Delete(cloud_params);
	cloud_params = params;
	cloud_calls++;
}
static void gw_close(void *ctx) { (void)ctx; D.closed = 1; closes++; }

static void pump(long long t)
{
	struct pkt p;
	for (int round = 0; round < 10000; round++) {
		int moved = 0;
		while (pop(&D.to_dev, &p)) { dev_input(p.b, p.n, t); moved = 1; }
		while (!D.closed && pop(&D.to_gw, &p)) { prov_att(&P, p.b, p.n, t); moved = 1; }
		if (!moved) return;
	}
}

static const char *param(const char *k) { return cJSON_GetStringValue(cJSON_GetObjectItem(cloud_params, k)); }

static char *b64(const uint8_t *b, size_t n)
{
	static char s[3][1024];
	static int i;
	i = (i + 1) % 3;
	EVP_EncodeBlock((unsigned char *)s[i], b, (int)n);
	for (char *c = s[i]; *c; c++)	/* URL-safe, as the cloud uses */
		if (*c == '+') *c = '-';
		else if (*c == '/') *c = '_';
	return s[i];
}

static void dev_reset(void)
{
	memset(&D, 0, sizeof D);
	D.rdt.send = dev_rdt_send;
	for (size_t i = 0; i < sizeof D.cert; i++) D.cert[i] = (uint8_t)(i * 7);
	for (size_t i = 0; i < 12; i++) D.devinfo[i] = (uint8_t)(0xd0 + i);
	for (size_t i = 0; i < 8; i++) D.devinfo[12 + i] = (uint8_t)(0x11 * (i + 1));
	for (size_t i = 20; i < 84; i++) D.devinfo[i] = (uint8_t)(0x80 + i);
	for (size_t i = 0; i < sizeof D.server_cert; i++) D.server_cert[i] = (uint8_t)(i * 13 + 1);
	for (int i = 0; i < 64; i++) { D.cloud_pub[i] = (uint8_t)(0x30 + i); D.cloud_sign[i] = (uint8_t)(0x90 + i); D.sign[i] = (uint8_t)(0x55 ^ i); }
}

static const struct prov_ops OPS = { .att = gw_att, .cloud = gw_cloud, .close = gw_close };
static const uint8_t MAC[6] = {0x54, 0xef, 0x44, 0x01, 0x02, 0x03};

static void start(long long t)
{
	struct prov_net net = { .idx = 0, .flags = 0, .iv = 0x12345678 };
	memcpy(net.key, NETKEY, 16);
	cloud_calls = closes = 0;
	cloud_method[0] = 0;
	prov_start(&P, &OPS, MAC, 21606, &net, t);
	CHECK(P.state == P_CONNECT);
	prov_connected(&P, t);
	pump(t);
}

static void answer_auth(long long t)
{
	CHECK(!strcmp(cloud_method, "_sync.ble_mesh_device_auth"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cloud_params, "pdid")) == 21606);
	CHECK(param("dev_cert") && !strcmp(param("dev_cert"), b64(D.cert, sizeof D.cert)));
	CHECK(param("dev_mesh_pub") && !strcmp(param("dev_mesh_pub"), b64(D.devinfo + 20, 64)));
	CHECK(param("manu_cert_id") && !strcmp(param("manu_cert_id"), "8877665544332211"));
	CHECK(param("dev_info") && !strcmp(param("dev_info"), "d0d1d2d3d4d5d6d7d8d9dadb"));
	CHECK(param("code") && !param("code")[0]);
	char js[2048];
	snprintf(js, sizeof js, "{\"sign\":\"%s\",\"pub\":\"%s\",\"server_cert\":\"%s\",\"did\":\"blt.3.test\"}",
		 b64(D.cloud_sign, 64), b64(D.cloud_pub, 64), b64(D.server_cert, sizeof D.server_cert));
	cJSON *r = cJSON_Parse(js);
	prov_cloud(&P, r, NULL, t);
	cJSON_Delete(r);
	pump(t);
}

static void answer_bind(long long t)
{
	CHECK(!strcmp(cloud_method, "_sync.ble_mesh_device_bind"));
	CHECK(param("did") && !strcmp(param("did"), "blt.3.test"));
	CHECK(param("mac") && !strcmp(param("mac"), "54:EF:44:01:02:03"));
	CHECK(param("sign") && !strcmp(param("sign"), b64(D.sign, 64)));
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cloud_params, "auth_only")));
	cJSON *r = cJSON_Parse("{\"static_oob\":\"102132435465768798a9bacbdcedfe0f\",\"address\":42,"
			       "\"appkey\":{\"key\":\"a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\",\"id\":\"1\",\"bind_id\":\"0\"},"
			       "\"elements\":[{\"num\":0,\"model_id\":[\"1000\",\"038f0000\"]},{\"num\":1,\"model_id\":[\"1000\"]}]}");
	prov_cloud(&P, r, NULL, t);
	cJSON_Delete(r);
	pump(t);
}

static void test_full(void)
{
	long long t = 5000;
	dev_reset();
	D.drop_frame = 3;
	start(t);
	CHECK(P.h_ver == H_VER && P.h_ctrl == H_CTRL && P.h_ctrl_cccd == H_CTRL_CCCD && P.h_auth == H_AUTH &&
	      P.h_auth_cccd == H_AUTH_CCCD);
	CHECK(!strcmp(P.fw_ver, "1.0.3_0001"));
	CHECK(P.state == P_AUTH && cloud_calls == 1);
	/* one unanswered call is retried */
	prov_cloud(&P, NULL, NULL, t);
	CHECK(P.state == P_AUTH && cloud_calls == 2);
	answer_auth(t);
	/* the dropped frame came back through the device's lost list */
	CHECK(!D.drop_frame);
	CHECK(P.state == P_BIND && D.stage == 7);
	answer_bind(t);
	CHECK(D.stage == 9 && D.closed && closes == 1);
	/* what the device decrypted */
	const uint8_t *m = D.plain;
	CHECK(D.plain_len == 69 + 24);
	CHECK(m[0] == 1 && m[1] == 16 && !memcmp(m + 2, P.devkey, 16));
	CHECK(m[18] == 2 && m[19] == 25 && !memcmp(m + 20, NETKEY, 16) && m[36] == 0 && m[37] == 0 && m[38] == 0 &&
	      m[39] == 0x78 && m[42] == 0x12 && m[43] == 42 && m[44] == 0);
	CHECK(m[45] == 3 && m[46] == 20 && m[47] == 0 && m[49] == 0 && !memcmp(m + 51, APPKEY, 16));
	CHECK(m[67] == 4 && m[68] == 24);
	static const uint8_t models[24] = {0, 0, 0, 0, 0, 0x10, 0, 0, 0, 0, 0x8f, 0x03, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0x10, 0, 0};
	CHECK(!memcmp(m + 69, models, 24));
	/* provision_done, then the version */
	CHECK(P.state == P_DONE && !strcmp(cloud_method, "_sync.ble_mesh_provision_done"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cloud_params, "result")) == 0);
	char hexkey[33];
	for (int i = 0; i < 16; i++) sprintf(hexkey + 2 * i, "%02x", D.devkey[i]);
	CHECK(param("device_key") && !strcmp(param("device_key"), hexkey));
	uint8_t d[32];
	SHA256(STATIC_OOB, 16, d);
	char hexauth[33];
	for (int i = 0; i < 16; i++) sprintf(hexauth + 2 * i, "%02x", d[i]);
	CHECK(param("auth") && !strcmp(param("auth"), hexauth));
	cJSON *ok = cJSON_CreateString("ok");
	prov_cloud(&P, ok, NULL, t);
	CHECK(P.state == P_INFO && !strcmp(cloud_method, "_sync.ble_mesh_dev_info") && !strcmp(param("fw_ver"), "1.0.3_0001"));
	prov_cloud(&P, ok, NULL, t);
	cJSON_Delete(ok);
	CHECK(P.state == P_FINISHED && P.ok && !strcmp(P.did, "blt.3.test") && prov_tick(&P, t) == -1);
}

static void test_reject(void)
{
	long long t = 5000;
	dev_reset();
	D.reject = 1;
	start(t);
	answer_auth(t);
	answer_bind(t);
	CHECK(P.state == P_DONE && cJSON_GetNumberValue(cJSON_GetObjectItem(cloud_params, "result")) == 1);
	prov_cloud(&P, NULL, NULL, t);	/* failure report: one attempt only */
	CHECK(P.state == P_FINISHED && !P.ok && P.error && strstr(P.error, "rejected"));
}

static void test_cloud_refuses(void)
{
	long long t = 5000;
	dev_reset();
	start(t);
	cJSON *e = cJSON_Parse("{\"code\":-1,\"message\":\"x\"}");
	prov_cloud(&P, NULL, e, t);
	cJSON_Delete(e);
	CHECK(P.state == P_FINISHED && !P.ok && closes == 1 && cloud_calls == 1);
}

static void test_failures_after_bind(void)
{
	long long t = 5000;
	dev_reset();
	start(t);
	answer_auth(t);
	CHECK(P.state == P_BIND);
	/* link loss while the cloud binds: the did is reported as failed */
	prov_disconnected(&P, t);
	CHECK(P.state == P_DONE && closes == 1 && !strcmp(cloud_method, "_sync.ble_mesh_provision_done") &&
	      cJSON_GetNumberValue(cJSON_GetObjectItem(cloud_params, "result")) == 1);
	prov_cloud(&P, cJSON_GetObjectItem(cloud_params, "did"), NULL, t);	/* any answer */
	CHECK(P.state == P_FINISHED && !P.ok);
	prov_cloud(&P, NULL, NULL, t);	/* late answers are ignored */
	CHECK(P.state == P_FINISHED);
}

static void test_timeouts(void)
{
	long long t = 5000;
	dev_reset();
	struct prov_net net = {0};
	prov_start(&P, &OPS, MAC, 1, &net, t);
	CHECK(prov_tick(&P, t) > 0);
	CHECK(prov_tick(&P, t + 16000) == -1 && !P.ok && !strcmp(P.error, "cannot connect"));
	/* a silent device */
	dev_reset();
	D.silent = 1;
	start(t);
	CHECK(P.state == P_SERVICE);
	CHECK(prov_tick(&P, t + 6000) == -1 && !strcmp(P.error, "no ATT response"));
	/* a device without the Mi service */
	dev_reset();
	prov_start(&P, &OPS, MAC, 1, &net, t);
	prov_connected(&P, t);
	struct pkt p;
	CHECK(pop(&D.to_dev, &p) && p.b[0] == 0x06);
	prov_att(&P, (uint8_t[]){0x01, 0x06, 1, 0, 0x0a}, 5, t);
	CHECK(P.state == P_FINISHED && !strcmp(P.error, "no Mi service"));
	/* a request from the device is answered with an error */
	dev_reset();
	prov_start(&P, &OPS, MAC, 1, &net, t);
	prov_connected(&P, t);
	pop(&D.to_dev, &p);
	prov_att(&P, (uint8_t[]){0x0a, 3, 0}, 3, t);
	CHECK(pop(&D.to_dev, &p) && p.n == 5 && p.b[0] == 0x01 && p.b[1] == 0x0a && p.b[2] == 3 && p.b[4] == 0x06);
	CHECK(P.state == P_SERVICE);
}

int main(void)
{
	test_rdt_format();
	test_full();
	test_reject();
	test_cloud_refuses();
	test_failures_after_bind();
	test_timeouts();
	cJSON_Delete(cloud_params);
	if (failures) { fprintf(stderr, "%d provisioning checks failed\n", failures); return 1; }
	printf("provisioning: RDT format, full session (lost frame, retry), reject, cloud refusal, link loss, timeouts passed\n");
	return 0;
}
