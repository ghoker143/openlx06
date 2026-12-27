/*
 * mina device identity for a new owner. After provisioning the stock miio_helper runs
 * "matool_identify_and_bind_device <uid>", which makes messagingagent
 *   1. generate a new device ID (UUID) and channel secret (base64 of 32 random bytes),
 *   2. register them: POST register_device_url (form) with
 *        sn, mac, deviceId, hardware, rom_version, rom_channel, country_code, locale, miot_did, bssid,
 *        payload = base64(seal(JSON)), nonce = UUID, hash_algorithm = SHA256,
 *        signature = base64(HMAC-SHA256(key = first 16 characters of the secret text, deviceId/sn/nonce)),
 *      where JSON = 03 01 {"id","secret","serial","mac","channel","cfe","linux","ramfs","sqafs","rootfs",
 *        "countryCode","romVersion","hardwareVersion","hardwareCode","flash_id","autoBindRefId","autoBindSign"}
 *      sealed with the server's RSA key (liblibma ma_encrypt_device_data, see minareg_seal);
 *      answer {"code": 0} (3020: device ID already in use → new ID),
 *   3. bind them to the user: POST micoapi_url/bind/ with payload = base64({"deviceID","hmac"}), userId, requestId;
 *      answer {"code":0,"data":"<deviceId>","message":...}.
 * The broker is serverList[hash(deviceId) % n] from the broker list (ServerAddressMonitor::selectAddress).
 * The App's speaker settings page talks to the speaker through this identity only.
 */
#define _GNU_SOURCE
#include "minareg.h"
#include "backend.h"
#include "https.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HTTP_TIMEOUT_MS 25000
#define USER_AGENT "MICO/LX06/release/1.94.13"

char *minareg_b64(const unsigned char *d, size_t n)
{
	char *o = malloc(4 * ((n + 2) / 3) + 1);
	if (o) EVP_EncodeBlock((unsigned char *)o, d, (int)n);
	return o;
}

void minareg_uuid(char out[37])
{
	unsigned char r[16];
	RAND_bytes(r, sizeof r);
	r[6] = (r[6] & 0x0f) | 0x40;
	r[8] = (r[8] & 0x3f) | 0x80;
	snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2],
		 r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

void minareg_secret(char out[45])
{
	unsigned char r[32];
	RAND_bytes(r, sizeof r);
	EVP_EncodeBlock((unsigned char *)out, r, sizeof r);
	OPENSSL_cleanse(r, sizeof r);
}

/* liblibma ma_utils_hash_value: hex digits outside the dashes, every 8 of them a big-endian word, XORed */
unsigned minareg_hash(const char *uuid)
{
	if (strlen(uuid) != 36) return 0;
	unsigned h = 0, w = 0;
	int digits = 0;
	for (int i = 0; uuid[i]; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (uuid[i] != '-') return 0;
			continue;
		}
		int c = uuid[i], v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
				 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (v < 0) return 0;
		w = w << 4 | (unsigned)v;
		if (++digits % 8 == 0) { h ^= w; w = 0; }
	}
	return h;
}

/* list: the broker list document (key = value lines, serverList = host:port,...) */
int minareg_pick_broker(const char *list, const char *devid, char *host, size_t hn, int *port)
{
	const char *s = strstr(list, "serverList");
	while (s && s != list && s[-1] != '\n') s = strstr(s + 1, "serverList");
	if (!s || !(s = strchr(s, '='))) return -1;
	s++;
	size_t len = strcspn(s, "\r\n");
	char *v = strndup(s, len), *save = NULL;
	if (!v) return -1;
	int n = 0;
	for (char *t = strtok_r(v, ",; \t", &save); t; t = strtok_r(NULL, ",; \t", &save)) n++;
	free(v);
	if (!n) return -1;
	int want = (int)(minareg_hash(devid) % (unsigned)n), i = 0, rc = -1;
	v = strndup(s, len);
	if (!v) return -1;
	for (char *t = strtok_r(v, ",; \t", &save); t; t = strtok_r(NULL, ",; \t", &save), i++) {
		if (i != want) continue;
		char *c = strrchr(t, ':');
		if (!c || (size_t)(c - t) >= hn) break;
		*port = atoi(c + 1);
		if (*port <= 0 || *port > 65535) break;
		memcpy(host, t, (size_t)(c - t));
		host[c - t] = 0;
		rc = 0;
		break;
	}
	free(v);
	return rc;
}

static size_t put_len(unsigned char *p, size_t n)
{
	if (n < 0x80) { p[0] = (unsigned char)(0x80 | n); return 1; }
	if (n < 0x4000) { p[0] = (unsigned char)(0x40 | n >> 8); p[1] = (unsigned char)n; return 2; }
	if (n < 0x200000) { p[0] = (unsigned char)(0x20 | n >> 16); p[1] = (unsigned char)(n >> 8); p[2] = (unsigned char)n; return 3; }
	p[0] = (unsigned char)(0x10 | n >> 24); p[1] = (unsigned char)(n >> 16); p[2] = (unsigned char)(n >> 8);
	p[3] = (unsigned char)n;
	return 4;
}

unsigned char *minareg_seal(const char *server_key_file, const char *secret, const unsigned char *plain, size_t n,
			    const unsigned char iv[16], size_t *out_len)
{
	size_t sl = strlen(secret);
	if (sl < 16 || n >= 0x10000000 - 16) return NULL;
	FILE *f = fopen(server_key_file, "r");
	EVP_PKEY *pk = f ? PEM_read_PUBKEY(f, NULL, NULL, NULL) : NULL;
	if (f) fclose(f);
	if (!pk) { fprintf(stderr, "minareg: cannot load server key %s\n", server_key_file); return NULL; }
	unsigned char *out = NULL, *rsa = NULL, *ct = NULL;
	size_t rl = 0;
	int cl = 0, fl = 0;
	EVP_PKEY_CTX *pc = EVP_PKEY_CTX_new(pk, NULL);
	EVP_CIPHER_CTX *cc = EVP_CIPHER_CTX_new();
	if (!pc || !cc || EVP_PKEY_encrypt_init(pc) <= 0 ||
	    EVP_PKEY_CTX_set_rsa_padding(pc, RSA_PKCS1_OAEP_PADDING) <= 0 ||
	    EVP_PKEY_CTX_set_rsa_oaep_md(pc, EVP_sha1()) <= 0 || EVP_PKEY_CTX_set_rsa_mgf1_md(pc, EVP_sha1()) <= 0 ||
	    EVP_PKEY_encrypt(pc, NULL, &rl, (const unsigned char *)secret, sl) <= 0 || !(rsa = malloc(rl)) ||
	    EVP_PKEY_encrypt(pc, rsa, &rl, (const unsigned char *)secret, sl) <= 0)
		goto out;
	if (!(ct = malloc(n + 16)) ||
	    !EVP_EncryptInit_ex(cc, EVP_aes_128_cbc(), NULL, (const unsigned char *)secret, iv) ||
	    !EVP_EncryptUpdate(cc, ct, &cl, plain, (int)n) || !EVP_EncryptFinal_ex(cc, ct + cl, &fl))
		goto out;
	cl += fl;
	size_t total = 1 + 16 + rl + 4 + (size_t)cl + 20, k = 0;
	if (!(out = malloc(total))) goto out;
	out[k++] = 4;
	memcpy(out + k, iv, 16);
	k += 16;
	memcpy(out + k, rsa, rl);
	k += rl;
	k += put_len(out + k, (size_t)cl);
	memcpy(out + k, ct, (size_t)cl);
	k += (size_t)cl;
	unsigned ml = 0;
	HMAC(EVP_sha1(), secret, (int)sl, out, k, out + k, &ml);
	*out_len = k + ml;
out:
	EVP_CIPHER_CTX_free(cc);
	EVP_PKEY_CTX_free(pc);
	EVP_PKEY_free(pk);
	free(rsa);
	free(ct);
	return out;
}

char *minareg_sign(const char *secret, const char *devid, const char *sn, const char *nonce)
{
	char *msg = NULL;
	unsigned char mac[32];
	unsigned ml = 0;
	if (strlen(secret) < 16 || asprintf(&msg, "%s/%s/%s", devid, sn, nonce) < 0) return NULL;
	HMAC(EVP_sha256(), secret, 16, (const unsigned char *)msg, strlen(msg), mac, &ml);
	free(msg);
	return minareg_b64(mac, ml);
}

char *minareg_bind_payload(const char *devid, const char *secret)
{
	unsigned char mac[20];
	unsigned ml = 0;
	if (strlen(secret) < 16) return NULL;
	HMAC(EVP_sha1(), secret, 16, (const unsigned char *)devid, strlen(devid), mac, &ml);
	char *h = minareg_b64(mac, ml), *out = NULL;
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "deviceID", devid);
	cJSON_AddStringToObject(j, "hmac", h ? h : "");
	char *s = cJSON_PrintUnformatted(j);
	if (h && s) out = minareg_b64((const unsigned char *)s, strlen(s));
	free(h);
	free(s);
	cJSON_Delete(j);
	return out;
}

/* ---- form encoding (curl_easy_escape) ---- */

struct form { char *s; size_t len, cap; int err; };

static void form_add(struct form *f, const char *key, const char *val)
{
	size_t need = f->len + strlen(key) + 3 * strlen(val) + 3;
	if (need > f->cap) {
		size_t c = f->cap ? f->cap : 512;
		while (c < need) c *= 2;
		char *p = realloc(f->s, c);
		if (!p) { f->err = 1; return; }
		f->s = p;
		f->cap = c;
	}
	f->len += (size_t)sprintf(f->s + f->len, "%s%s=", f->len ? "&" : "", key);
	for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-._~", *p))
			f->s[f->len++] = (char)*p;
		else
			f->len += (size_t)sprintf(f->s + f->len, "%%%02X", *p);
	}
	f->s[f->len] = 0;
}

/* ---- the flow ---- */

static int code_of(const cJSON *j)
{
	const cJSON *c = cJSON_GetObjectItem(j, "code");
	if (cJSON_IsNumber(c)) return c->valueint;
	if (cJSON_IsString(c) && *c->valuestring) return atoi(c->valuestring);
	return -1;
}

static int https_io(void *ctx, const char *method, const char *url, const char *body, char **resp)
{
	(void)ctx;
	return https_request(method, url, body, USER_AGENT, NULL, resp, HTTP_TIMEOUT_MS);
}

/* DeviceAPI::request uses a different cookie from register_device: the signed text omits the SN. */
static int device_cookie(const struct config *cfg, const char *devid, const char *secret, const char *nonce,
			 char *out, size_t size)
{
	struct config *a = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	const char *sn = config_get(a, "sn", "");
	char msg[128], *token = NULL;
	unsigned char mac[32];
	int rc = -1, n = snprintf(msg, sizeof msg, "%s/%s", devid, nonce);
	if (*sn && !strpbrk(sn, ";\r\n") && *devid && !strpbrk(devid, ";\r\n") && strlen(secret) >= 16 &&
	    n > 0 && (size_t)n < sizeof msg && HMAC(EVP_sha256(), secret, 16, (unsigned char *)msg, n, mac, NULL))
		token = minareg_b64(mac, sizeof mac);
	if (token) {
		n = snprintf(out, size, "deviceId=%s; deviceToken=%s; nonce=%s; sn=%s", devid, token, nonce, sn);
		rc = n > 0 && (size_t)n < size ? 0 : -1;
	}
	free(token);
	config_free(a);
	return rc;
}

long long mina_super_admin(const struct config *cfg, const char *devid, const char *secret, long long owner)
{
	char nonce[37], rid[37], url[512], cookie[512], *resp = NULL;
	long long uid = -1;
	minareg_uuid(nonce);
	minareg_uuid(rid);
	if (device_cookie(cfg, devid, secret, nonce, cookie, sizeof cookie)) return -1;
	int n = snprintf(url, sizeof url, "%s/device/super_admin?master=true&requestId=%s&userId=%lld",
			 config_get(cfg, "mina.api_url", "https://api2.mina.mi.com"), rid, owner);
	if (n < 0 || (size_t)n >= sizeof url) return -1;
	int st = https_request("GET", url, NULL, USER_AGENT, cookie, &resp, 5000);
	cJSON *j = resp ? cJSON_Parse(resp) : NULL;
	cJSON *code = cJSON_GetObjectItem(j, "code"), *data = cJSON_GetObjectItem(j, "data");
	if (st == 200 && cJSON_IsNumber(code)) {
		if (code->valuedouble == 612) uid = 0;
		if (code->valuedouble == 0 && cJSON_IsNumber(data) && data->valuedouble >= 0 &&
		    data->valuedouble < 9007199254740992. && (long long)data->valuedouble == data->valuedouble)
			uid = (long long)data->valuedouble;
	}
	if (uid < 0) fprintf(stderr, "mina: admin query failed (HTTP %d, code %d)\n", st, code_of(j));
	cJSON_Delete(j);
	free(resp);
	return uid;
}

/* The stock mpas asks this for its room name. It wants a second token (matool_request_access_token), which the
 * device cookie buys; it lives for about 15 hours, but asking anew costs one request and nothing to keep. */
cJSON *mina_places(const struct config *cfg, const char *devid, const char *secret, long long owner, const char *dids)
{
	char nonce[37], rid[37], url[4096], cookie[1024], body[128], *resp = NULL;
	cJSON *out = NULL, *j = NULL;
	minareg_uuid(nonce);
	minareg_uuid(rid);
	if (device_cookie(cfg, devid, secret, nonce, cookie, sizeof cookie)) return NULL;
	size_t cl = strlen(cookie);
	snprintf(cookie + cl, sizeof cookie - cl, "; userId=%lld", owner);
	snprintf(url, sizeof url, "%s/device_token/v2/renew", config_get(cfg, "mina.api_url", "https://api2.mina.mi.com"));
	snprintf(body, sizeof body, "hash_algorithm=SHA256&requestId=%s", rid);
	int st = https_request("POST", url, body, USER_AGENT, cookie, &resp, 5000);
	j = resp ? cJSON_Parse(resp) : NULL;
	cJSON *data = cJSON_GetObjectItem(j, "data");
	const char *token = cJSON_GetStringValue(cJSON_GetObjectItem(data, "token"));
	const char *sign = cJSON_GetStringValue(cJSON_GetObjectItem(data, "signature"));
	if (st != 200 || code_of(j) || !token || !sign || strpbrk(token, ";\r\n") || strpbrk(sign, ";\r\n")) {
		fprintf(stderr, "mina: no device token (HTTP %d, code %d)\n", st, code_of(j));
		goto out;
	}
	cl = strlen(cookie);
	int n = snprintf(cookie + cl, sizeof cookie - cl, "; deviceTokenV2=%s; signatureV2=%s", token, sign);
	int u = snprintf(url, sizeof url, "%s/proxyCloud/iot/getDeviceInfoByDid?uid=%lld&deviceId=%s&dids=%s",
			 config_get(cfg, "mina.places_url", "https://api.music.xiaomi.com"), owner, devid, dids);
	if (n < 0 || (size_t)n >= sizeof cookie - cl || u < 0 || (size_t)u >= sizeof url) goto out;
	free(resp);
	resp = NULL;
	cJSON_Delete(j);
	st = https_request("GET", url, NULL, USER_AGENT, cookie, &resp, 5000);
	j = resp ? cJSON_Parse(resp) : NULL;
	data = cJSON_GetObjectItem(j, "data");
	if (st != 200 || !cJSON_IsArray(data)) {
		fprintf(stderr, "mina: no device places (HTTP %d)\n", st);
		goto out;
	}
	out = cJSON_CreateArray();
	const cJSON *d;
	cJSON_ArrayForEach(d, data) {
		static const char *const keys[][2] = { { "did", "did" }, { "name", "deviceName" }, { "room", "roomName" } };
		cJSON *o = cJSON_CreateObject();
		for (unsigned i = 0; i < 3; i++) {
			const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(d, keys[i][1]));
			char *t = strdup(v ? v : "");
			if (!t) continue;
			for (size_t k = strlen(t); k && t[k - 1] == ' '; ) t[--k] = 0;	/* default names are padded */
			cJSON_AddStringToObject(o, keys[i][0], t);
			free(t);
		}
		cJSON_AddItemToArray(out, o);
	}
out:
	cJSON_Delete(j);
	free(resp);
	return out;
}

/* 0 registered, 1 the ID is taken (try another), -1 error */
static int do_register(const struct config *cfg, const struct minareg_io *io, const struct minareg_dev *dev,
		       const char *devid, const char *secret)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "id", devid);
	cJSON_AddStringToObject(j, "secret", secret);
	cJSON_AddStringToObject(j, "serial", dev->sn);
	cJSON_AddStringToObject(j, "mac", dev->mac);
	cJSON_AddStringToObject(j, "channel", "release");
	cJSON_AddStringToObject(j, "cfe", "0.0.0");
	cJSON_AddStringToObject(j, "linux", "0.0.0");
	cJSON_AddStringToObject(j, "ramfs", "0.0.0");
	cJSON_AddStringToObject(j, "sqafs", "0.0.0");
	cJSON_AddStringToObject(j, "rootfs", "0.0.0");
	cJSON_AddStringToObject(j, "countryCode", "CN");
	cJSON_AddStringToObject(j, "romVersion", config_get(cfg, "miot.fw_ver", "1.94.13"));
	cJSON_AddStringToObject(j, "hardwareVersion", "LX06");
	cJSON_AddStringToObject(j, "hardwareCode", "");
	cJSON_AddStringToObject(j, "flash_id", config_get(cfg, "mina.flash_id", ""));
	cJSON_AddStringToObject(j, "autoBindRefId", "");
	cJSON_AddStringToObject(j, "autoBindSign", "");
	char *js = cJSON_PrintUnformatted(j);
	cJSON_Delete(j);
	if (!js) return -1;
	size_t jl = strlen(js), sealed_len = 0;
	unsigned char *plain = malloc(jl + 2), iv[16];
	if (!plain) { free(js); return -1; }
	plain[0] = 3;
	plain[1] = 1;
	memcpy(plain + 2, js, jl);
	OPENSSL_cleanse(js, jl);
	free(js);
	RAND_bytes(iv, sizeof iv);
	unsigned char *sealed = minareg_seal(config_get(cfg, "mina.server_key", "/etc/lx06/mina-server.pem"), secret,
					     plain, jl + 2, iv, &sealed_len);
	OPENSSL_cleanse(plain, jl + 2);
	free(plain);
	char *payload = sealed ? minareg_b64(sealed, sealed_len) : NULL;
	free(sealed);
	char nonce[37];
	minareg_uuid(nonce);
	char *sig = minareg_sign(secret, devid, dev->sn, nonce);
	if (!payload || !sig) { free(payload); free(sig); return -1; }

	struct form f = { 0 };	/* std::map order */
	form_add(&f, "bssid", dev->bssid);
	form_add(&f, "country_code", "CN");
	form_add(&f, "deviceId", devid);
	form_add(&f, "hardware", "LX06");
	form_add(&f, "hash_algorithm", "SHA256");
	form_add(&f, "locale", "zh_CN");
	form_add(&f, "mac", dev->mac);
	form_add(&f, "miot_did", dev->did);
	form_add(&f, "nonce", nonce);
	form_add(&f, "payload", payload);
	form_add(&f, "rom_channel", "release");
	form_add(&f, "rom_version", config_get(cfg, "miot.fw_ver", "1.94.13"));
	form_add(&f, "signature", sig);
	form_add(&f, "sn", dev->sn);
	free(payload);
	free(sig);
	if (f.err) { free(f.s); return -1; }
	char *resp = NULL;
	int st = io->request(io->ctx, "POST",
			     config_get(cfg, "mina.register_url", "https://api2.mina.mi.com/brokerlist/register_device"),
			     f.s, &resp);
	free(f.s);
	cJSON *r = resp ? cJSON_Parse(resp) : NULL;
	int code = code_of(r), rc = -1;
	if (st == 200 && code == 0) rc = 0;
	else if (code == 3020) rc = 1;
	else fprintf(stderr, "minareg: register_device failed (HTTP %d): %.300s\n", st, resp ? resp : "");
	cJSON_Delete(r);
	free(resp);
	return rc;
}

static int do_bind(const struct config *cfg, const struct minareg_io *io, const char *uid, const char *devid,
		   const char *secret)
{
	char *payload = minareg_bind_payload(devid, secret), rid[37], url[256];
	if (!payload) return -1;
	minareg_uuid(rid);
	struct form f = { 0 };
	form_add(&f, "payload", payload);
	form_add(&f, "requestId", rid);
	form_add(&f, "userId", uid);
	free(payload);
	snprintf(url, sizeof url, "%s/bind/", config_get(cfg, "mina.api_url", "https://api2.mina.mi.com"));
	char *resp = NULL;
	int st = f.err ? -1 : io->request(io->ctx, "POST", url, f.s, &resp), rc = -1;
	free(f.s);
	cJSON *r = resp ? cJSON_Parse(resp) : NULL;
	const char *data = cJSON_GetStringValue(cJSON_GetObjectItem(r, "data"));
	if (st == 200 && code_of(r) == 0 && data && !strcmp(data, devid)) rc = 0;
	else fprintf(stderr, "minareg: bind failed (HTTP %d): %.300s\n", st, resp ? resp : "");
	cJSON_Delete(r);
	free(resp);
	return rc;
}

static int write_identity(const char *path, const char *devid, const char *secret, const char *host, int port)
{
	char tmp[512];
	if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) return -1;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	FILE *f = fdopen(fd, "w");
	if (!f) { close(fd); unlink(tmp); return -1; }
	fprintf(f, "channel_secret = \"%s\"\ndevice_id = \"%s\"\nbroker_host = \"%s\"\nbroker_port = \"%d\"\n", secret,
		devid, host, port);
	int bad = fflush(f) || fsync(fileno(f));
	if (fclose(f) || bad || rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}

int minareg_run(const struct config *cfg, const char *uid, const struct minareg_dev *dev, const struct minareg_io *io)
{
	struct minareg_io def = { https_io, NULL };
	if (!io) io = &def;
	if (!uid || !*uid || !dev->sn || !*dev->sn || !dev->mac || !dev->did) {
		fprintf(stderr, "minareg: missing uid, sn, mac or did\n");
		return -1;
	}
	char devid[37], secret[45];
	int r = 1;
	for (int i = 0; i < 5 && r == 1; i++) {
		minareg_uuid(devid);
		minareg_secret(secret);
		r = do_register(cfg, io, dev, devid, secret);
	}
	if (r) { OPENSSL_cleanse(secret, sizeof secret); return -1; }
	fprintf(stderr, "minareg: device registered\n");
	if (do_bind(cfg, io, uid, devid, secret)) { OPENSSL_cleanse(secret, sizeof secret); return -1; }
	fprintf(stderr, "minareg: bound to the owner\n");

	const char *path = config_get(cfg, "mina.identity", "/data/lx06/mina.id");
	char host[128] = "", *list = NULL;
	int port = 0;
	int st = io->request(io->ctx, "GET",
			     config_get(cfg, "mina.broker_list_url", "https://broker.mina.mi.com/miwifi-broker/list"), NULL,
			     &list);
	if (st != 200 || !list || minareg_pick_broker(list, devid, host, sizeof host, &port)) {
		/* the ID is bound already: keep it with the previous broker rather than lose it */
		struct config *old = config_load(path);
		snprintf(host, sizeof host, "%s", config_get(old, "broker_host", ""));
		port = atoi(config_get(old, "broker_port", "1883"));
		config_free(old);
		fprintf(stderr, "minareg: no broker list (HTTP %d), keeping %s\n", st, *host ? host : "none");
	}
	free(list);
	int rc = write_identity(path, devid, secret, host, port);
	OPENSSL_cleanse(secret, sizeof secret);
	if (rc) fprintf(stderr, "minareg: cannot write %s (%s)\n", path, strerror(errno));
	else fprintf(stderr, "minareg: identity saved, broker %s:%d\n", host, port);
	return rc;
}
