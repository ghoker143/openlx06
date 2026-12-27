/* LX06 Wi-Fi setup service on the LE ATT fixed channel. One phone and one
 * setup session at a time. The AP listener stays available during discovery. */
#define _GNU_SOURCE
#include "ble_wifi.h"
#include "hci.h"
#include <errno.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PART 19
#define MAX_DATA (16 * PART)
#define LAST 21

struct ble_wifi {
	struct hci *radio;
	int listener, peer;
	time_t last;
	EVP_PKEY *pub;
	uint8_t adv[31], adv_len;
	unsigned notify;
	int ready, total, next, applying;
	uint8_t key[32], data[MAX_DATA];
};

static time_t uptime(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static int advertise(struct ble_wifi *b)
{
	/* Manufacturer 038f, speaker, protocol 7, unconfigured, LX06, CN. */
	const uint8_t rsp[] = {9, 0xff, 0x8f, 3, 0x92, 7, 2, 8, 2, 0};
	return hci_peripheral(b->radio, b->adv, b->adv_len, rsp, sizeof rsp);
}

static void reset_key(struct ble_wifi *b)
{
	OPENSSL_cleanse(b->key, sizeof b->key);
	OPENSSL_cleanse(b->data, sizeof b->data);
	b->ready = b->total = b->next = 0;
}

static void disconnect_phone(struct ble_wifi *b)
{
	if (b->peer >= 0) close(b->peer);
	b->peer = -1;
	b->notify = 0;
	reset_key(b);
}

void ble_wifi_close(struct ble_wifi *b)
{
	if (!b) return;
	disconnect_phone(b);
	if (b->listener >= 0) close(b->listener);
	if (b->radio) { hci_advertise_stop(b->radio); hci_close(b->radio); }
	EVP_PKEY_free(b->pub);
	free(b);
}

struct ble_wifi *ble_wifi_open(const char *pubkey, const char *sn)
{
	FILE *f = fopen(pubkey, "r");
	if (!f) return NULL;
	struct ble_wifi *b = calloc(1, sizeof *b);
	if (!b) { fclose(f); return NULL; }
	b->listener = b->peer = -1;
	b->pub = PEM_read_PUBKEY(f, NULL, NULL, NULL);
	fclose(f);
	if (!b->pub || !EVP_PKEY_is_a(b->pub, "RSA") || EVP_PKEY_get_size(b->pub) > MAX_DATA) goto fail;
	/* Linux sockaddr_l2, LE public address, CID 4 (the target has no BlueZ headers). */
	struct { sa_family_t family; uint16_t psm; uint8_t addr[6]; uint16_t cid; uint8_t type; }
		a = { .family = AF_BLUETOOTH, .cid = 4, .type = 1 };
	b->radio = hci_open(0);
	if (!b->radio) goto fail;
	b->listener = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (b->listener < 0 || bind(b->listener, (struct sockaddr *)&a, sizeof a) || listen(b->listener, 1)) goto fail;
	memcpy(b->adv, (uint8_t[]){2, 1, 0x1a, 0, 9}, 5);
	int n = snprintf((char *)b->adv + 5, 26, "小爱音箱-%s", strlen(sn) >= 4 ? sn + strlen(sn) - 4 : "LX06");
	b->adv[3] = 1 + n;
	b->adv_len = 5 + n;
	if (advertise(b)) goto fail;
	return b;
fail:
	ble_wifi_close(b);
	return NULL;
}

static int send_pdu(struct ble_wifi *b, const uint8_t *p, size_t n)
{
	return send(b->peer, p, n, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)n ? 0 : -1;
}

static int notify(struct ble_wifi *b, int handle, const uint8_t *p, size_t n)
{
	if (!n || n > MAX_DATA || !(b->notify & (1u << handle))) return -1;
	uint8_t pkt[23] = { 0x1b, handle, 0 };
	for (size_t off = 0; off < n; off += PART) {
		size_t k = n - off > PART ? PART : n - off;
		pkt[3] = ((n - 1) / PART << 4) | (off / PART);
		memcpy(pkt + 4, p + off, k);
		if (send_pdu(b, pkt, 4 + k)) return -1;
	}
	return 0;
}

static int new_key(struct ble_wifi *b)
{
	reset_key(b);
	uint8_t wrapped[MAX_DATA];
	size_t n = sizeof wrapped;
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(b->pub, NULL);
	b->ready = ctx && RAND_bytes(b->key, sizeof b->key) == 1 && EVP_PKEY_encrypt_init(ctx) > 0 &&
		EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_OAEP_PADDING) > 0 &&
		EVP_PKEY_encrypt(ctx, wrapped, &n, b->key, sizeof b->key) > 0 && !notify(b, 5, wrapped, n);
	EVP_PKEY_CTX_free(ctx);
	if (!b->ready) reset_key(b);
	return b->ready ? 0 : -1;
}

/* The stock phone protocol uses the first 16 bytes of the per-connection key as its IV. */
static int crypt_data(struct ble_wifi *b, int enc, uint8_t *out, const uint8_t *in, int n)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int k = 0, tail = 0;
	int ok = c && EVP_CipherInit_ex(c, EVP_aes_256_cbc(), NULL, b->key, b->key, enc) == 1 &&
		EVP_CipherUpdate(c, out, &k, in, n) == 1 && EVP_CipherFinal_ex(c, out + k, &tail) == 1;
	EVP_CIPHER_CTX_free(c);
	return ok ? k + tail : -1;
}

void ble_wifi_result(struct ble_wifi *b, int code, uint64_t did)
{
	b->applying = 0;
	if (!b->ready) return;
	char msg[96];
	if (code) snprintf(msg, sizeof msg, "{\"code\":\"%d\",\"info\":\"failed\"}", code);
	else snprintf(msg, sizeof msg, "{\"code\":\"0\",\"did\":\"%llu\"}", (unsigned long long)did);
	uint8_t out[sizeof msg + 16];
	int n = crypt_data(b, 1, out, (const uint8_t *)msg, strlen(msg));
	if (n > 0) notify(b, 20, out, n);
	reset_key(b);
}

static cJSON *router(struct ble_wifi *b, int n)
{
	uint8_t plain[MAX_DATA + 16];
	int len = crypt_data(b, 0, plain, b->data, n);
	cJSON *j = NULL, *cfg = NULL;
	if (len > 0) {
		plain[len] = 0;
		if (plain[len - 1] == 0) len--;
		if (!memchr(plain, 0, len)) j = cJSON_ParseWithLengthOpts((char *)plain, len + 1, NULL, 1);
	}
	OPENSSL_cleanse(plain, sizeof plain);
	const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "ssid"));
	const char *pass = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "password"));
	const char *key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "k"));
	const char *country = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "c"));
	const cJSON *uid = cJSON_GetObjectItemCaseSensitive(j, "uid");
	const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "url"));
	if (ssid && *ssid && pass && key && *key && (cJSON_IsString(uid) || cJSON_IsNumber(uid)) && (!url || !*url)) {
		cfg = cJSON_CreateObject();
		cJSON_AddStringToObject(cfg, "ssid", ssid);
		cJSON_AddStringToObject(cfg, "passwd", pass);
		cJSON_AddItemToObject(cfg, "uid", cJSON_Duplicate(uid, 1));
		cJSON_AddStringToObject(cfg, "bind_key", key);
		cJSON_AddStringToObject(cfg, "country_domain", country && *country ? country : "cn");
		cJSON_AddStringToObject(cfg, "config_type", "ble");
	}
	cJSON_Delete(j);
	return cfg;
}

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* One primary service. Each pair comprises write declaration/value,
 * notify declaration/value and a CCCD. UUIDs in ATT are little endian. */
static void uuid(uint8_t *p, int h)
{
	static const uint8_t ids[] = { 0x10, 0x14, 0x16, 0x12 };
	memcpy(p, (uint8_t[]){6,5,4,3,2,1,3,0,2,0,1,0,1,0xbe,0xbe,0x8c}, 16);
	if (h != 1) p[0] = ids[(h - 2) / 5] + ((h - 2) % 5 == 3);
}

static int attr(int h, uint8_t *v)
{
	if (h == 1) { v[0] = 0; v[1] = 0x28; }
	else if (h % 5 == 1) { v[0] = 2; v[1] = 0x29; }
	else if (h % 5 == 2 || h % 5 == 4) { v[0] = 3; v[1] = 0x28; }
	else { uuid(v, h); return 16; }
	return 2;
}

static int value(struct ble_wifi *b, int h, uint8_t *v)
{
	if (h == 1) { uuid(v, 1); return 16; }
	if (h % 5 == 1) { v[0] = (b->notify >> (h - 1)) & 1; v[1] = 0; return 2; }
	if (h % 5 != 2 && h % 5 != 4) return 0;
	v[0] = h % 5 == 2 ? 8 : 16;
	v[1] = h + 1;
	v[2] = 0;
	uuid(v + 3, h + 1);
	return 19;
}

static int att_error(struct ble_wifi *b, int op, int h, int err)
{
	uint8_t p[] = {1, op, h, h >> 8, err};
	return send_pdu(b, p, sizeof p);
}

static int att(struct ble_wifi *b, const uint8_t *p, int n, cJSON **cfg)
{
	int op = p[0], h = n >= 3 ? le16(p + 1) : 0;
	uint8_t out[23] = {op + 1};
	if (op == 2 && n == 3) { out[1] = 23; return send_pdu(b, out, 3); }
	if (op == 4 || op == 6 || op == 8 || op == 0x10) {
		if (n < 5) return att_error(b, op, h, 4);
		int end = le16(p + 3);
		if (!h || end < h) return att_error(b, op, h, 1);
		if (op == 6 && h == 1 && n == 23 && le16(p + 5) == 0x2800) {
			uuid(out + 1, 1);
			if (!memcmp(out + 1, p + 7, 16)) return send_pdu(b, (uint8_t[]){7,1,0,LAST,0}, 5);
		}
		for (int i = h; i <= LAST && i <= end; i++) {
			out[2] = i;
			int k = attr(i, out + 4);
			if (op == 4) { out[1] = k == 2 ? 1 : 2; return send_pdu(b, out, 4 + k); }
			if (n != k + 5 || memcmp(out + 4, p + 5, k)) continue;
			if (op == 0x10 && i == 1) {
				out[1] = 20; out[4] = LAST; out[5] = 0; uuid(out + 6, 1);
				return send_pdu(b, out, 22);
			}
			if (op == 8 && (k = value(b, i, out + 4))) { out[1] = k + 2; return send_pdu(b, out, 4 + k); }
		}
		return att_error(b, op, h, 10);
	}
	if (op & 0x40) return 0; /* commands have no response */
	if (!h || h > LAST) return att_error(b, op, h, 1);
	if (op == 10 && n == 3) {
		int k = value(b, h, out + 1);
		return k ? send_pdu(b, out, 1 + k) : att_error(b, op, h, 2);
	}
	if (op != 0x12) return att_error(b, op, h, 6);
	if (h > 1 && h % 5 == 1) {
		if (n != 5 || le16(p + 3) > 1) return att_error(b, op, h, 13);
		if (p[3]) b->notify |= 1u << (h - 1); else b->notify &= ~(1u << (h - 1));
		return send_pdu(b, out, 1);
	}
	if (h == 8 && (b->notify & (1u << 10))) {
		static const uint8_t version[] = "{\"hardware\":\"LX06\",\"version\":\"1.94.13\",\"channel\":\"stable\"}";
		if (send_pdu(b, out, 1)) return -1;
		return notify(b, 10, version, sizeof version);
	}
	if (h == 3 && n >= 4 && (b->notify & (1u << 5))) {
		if (b->applying) return att_error(b, op, h, 14);
		if (send_pdu(b, out, 1)) return -1;
		return new_key(b);
	}
	if (h != 18 || !b->ready || !(b->notify & (1u << 20))) return att_error(b, op, h, 3);
	if (b->applying) return att_error(b, op, h, 14);
	if (n < 5 || n > 23) return att_error(b, op, h, 13);
	int i = p[3] & 15, total = 1 + (p[3] >> 4);
	if (!i) { b->next = 0; b->total = total; }
	if (total != b->total || i != b->next || i >= total || (i + 1 < total && n != 23))
		return att_error(b, op, h, 13);
	memcpy(b->data + i * PART, p + 4, n - 4);
	if (send_pdu(b, out, 1)) return -1;
	if (++b->next == total) {
		*cfg = router(b, i * PART + n - 4);
		if (*cfg) b->applying = 1;
		else ble_wifi_result(b, 1, 0);
	}
	return 0;
}

int ble_wifi_fd(struct ble_wifi *b) { return !b ? -1 : b->peer >= 0 ? b->peer : b->listener; }

cJSON *ble_wifi_read(struct ble_wifi *b, short events)
{
	if (!b) return NULL;
	if (b->peer < 0) {
		if (events & POLLIN) {
			b->peer = accept4(b->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
			b->last = uptime();
		}
		return NULL;
	}
	if (!events && (b->applying || uptime() - b->last < 60)) return NULL;
	if (events & POLLIN) {
		uint8_t p[23];
		ssize_t n = recv(b->peer, p, sizeof p, MSG_TRUNC);
		cJSON *cfg = NULL;
		if (n > 0 && n <= (ssize_t)sizeof p && !att(b, p, n, &cfg)) {
			b->last = uptime();
			return cfg;
		}
	}
	disconnect_phone(b);
	advertise(b);
	return NULL;
}
