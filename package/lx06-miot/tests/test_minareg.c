/* mina registration: sealing, signatures, broker choice and the whole flow against a fake server. */
#define _GNU_SOURCE
#include "minareg.h"
#include "backend.h"
#include <assert.h>
#include <cjson/cJSON.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static EVP_PKEY *server;
static char dir[64], keyfile[128], idfile[128], conffile[128];

static unsigned char *unb64(const char *s, size_t *n)
{
	size_t l = strlen(s);
	unsigned char *o = malloc(l + 1);
	int r = EVP_DecodeBlock(o, (const unsigned char *)s, (int)l);
	assert(r >= 0);
	while (l && s[l - 1] == '=') { l--; r--; }
	*n = (size_t)r;
	return o;
}

static char *form_get(const char *body, const char *key)
{
	size_t kl = strlen(key);
	for (const char *p = body; p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
		if (strncmp(p, key, kl) || p[kl] != '=') continue;
		const char *v = p + kl + 1;
		size_t n = strcspn(v, "&");
		char *o = malloc(n + 1), *q = o;
		for (size_t i = 0; i < n; i++) {
			if (v[i] == '%') { unsigned c; sscanf(v + i + 1, "%2X", &c); *q++ = (char)c; i += 2; }
			else *q++ = v[i];
		}
		*q = 0;
		return o;
	}
	return NULL;
}

/* opens the sealed payload like the server: returns the secret and the plain text */
static void unseal(const unsigned char *d, size_t n, char *secret, char **plain, size_t *pn)
{
	assert(n > 1 + 16 + 256 + 1 + 20 && d[0] == 4);
	const unsigned char *iv = d + 1, *rsa = d + 17;
	EVP_PKEY_CTX *pc = EVP_PKEY_CTX_new(server, NULL);
	size_t sl = 256;
	assert(EVP_PKEY_decrypt_init(pc) > 0 && EVP_PKEY_CTX_set_rsa_padding(pc, RSA_PKCS1_OAEP_PADDING) > 0 &&
	       EVP_PKEY_CTX_set_rsa_oaep_md(pc, EVP_sha1()) > 0);
	assert(EVP_PKEY_decrypt(pc, (unsigned char *)secret, &sl, rsa, 256) > 0);
	secret[sl] = 0;
	EVP_PKEY_CTX_free(pc);
	unsigned char mac[20];
	unsigned ml;
	HMAC(EVP_sha1(), secret, (int)sl, d, n - 20, mac, &ml);
	assert(!memcmp(mac, d + n - 20, 20));
	const unsigned char *p = d + 17 + 256;
	size_t cl;
	if (*p & 0x80) { cl = *p & 0x7f; p += 1; }
	else { assert(*p & 0x40); cl = (size_t)(p[0] & 0x3f) << 8 | p[1]; p += 2; }
	assert(p + cl + 20 == d + n);
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	*plain = malloc(cl + 1);
	int a = 0, b = 0;
	assert(EVP_DecryptInit_ex(c, EVP_aes_128_cbc(), NULL, (const unsigned char *)secret, iv) &&
	       EVP_DecryptUpdate(c, (unsigned char *)*plain, &a, p, (int)cl) &&
	       EVP_DecryptFinal_ex(c, (unsigned char *)*plain + a, &b));
	EVP_CIPHER_CTX_free(c);
	*pn = (size_t)(a + b);
	(*plain)[*pn] = 0;
}

static struct { int registers, taken, binds, lists; char devid[64], secret[64]; } srv;

static int fake(void *ctx, const char *method, const char *url, const char *body, char **resp)
{
	(void)ctx;
	if (!strcmp(method, "GET")) {
		assert(!strcmp(url, "https://broker.mina.mi.com/miwifi-broker/list") && !body);
		srv.lists++;
		*resp = strdup("other=1\nserverList=10.0.0.1:1883,10.0.0.2:1884;10.0.0.3:1885\n");
		return 200;
	}
	if (strstr(url, "/brokerlist/register_device")) {
		srv.registers++;
		char *payload = form_get(body, "payload"), *devid = form_get(body, "deviceId"), *sn = form_get(body, "sn"),
		     *nonce = form_get(body, "nonce"), *sig = form_get(body, "signature");
		char *mac = form_get(body, "mac"), *did = form_get(body, "miot_did"), *alg = form_get(body, "hash_algorithm");
		assert(payload && devid && sn && nonce && sig && mac && did && alg);
		assert(!strcmp(sn, "12345/A6XX67890") && !strcmp(mac, "AA:BB:CC:DD:EE:FF") && !strcmp(did, "123456789"));
		assert(!strcmp(alg, "SHA256") && strlen(devid) == 36 && strlen(nonce) == 36);
		size_t n, pn;
		unsigned char *d = unb64(payload, &n);
		char secret[257], *plain;
		unseal(d, n, secret, &plain, &pn);
		assert(strlen(secret) == 44 && plain[0] == 3 && plain[1] == 1);
		cJSON *j = cJSON_Parse(plain + 2);
		assert(j && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "id")), devid));
		assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "secret")), secret));
		assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "serial")), sn));
		assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "hardwareVersion")), "LX06"));
		/* the signature: HMAC-SHA256 keyed with the first 16 characters of the secret text */
		char msg[256];
		snprintf(msg, sizeof msg, "%s/%s/%s", devid, sn, nonce);
		unsigned char h[32];
		unsigned hl;
		HMAC(EVP_sha256(), secret, 16, (unsigned char *)msg, strlen(msg), h, &hl);
		char *want = minareg_b64(h, hl);
		assert(!strcmp(want, sig));
		free(want);
		int taken = srv.registers <= srv.taken;
		if (!taken) { strcpy(srv.devid, devid); strcpy(srv.secret, secret); }
		cJSON_Delete(j);
		free(plain); free(d); free(payload); free(devid); free(sn); free(nonce); free(sig); free(mac); free(did); free(alg);
		*resp = strdup(taken ? "{\"code\":\"3020\",\"message\":\"used\"}" : "{\"code\":\"0\",\"message\":\"Success\"}");
		return 200;
	}
	if (!strcmp(url, "https://api2.mina.mi.com/bind/")) {
		srv.binds++;
		char *payload = form_get(body, "payload"), *uid = form_get(body, "userId"), *rid = form_get(body, "requestId");
		assert(payload && uid && rid && !strcmp(uid, "4242") && strlen(rid) == 36);
		size_t n;
		unsigned char *d = unb64(payload, &n);
		char *js = strndup((char *)d, n);
		cJSON *j = cJSON_Parse(js);
		const char *devid = cJSON_GetStringValue(cJSON_GetObjectItem(j, "deviceID"));
		assert(devid && !strcmp(devid, srv.devid));
		unsigned char h[20];
		unsigned hl;
		HMAC(EVP_sha1(), srv.secret, 16, (const unsigned char *)devid, strlen(devid), h, &hl);
		char *want = minareg_b64(h, hl);
		assert(!strcmp(want, cJSON_GetStringValue(cJSON_GetObjectItem(j, "hmac"))));
		asprintf(resp, "{\"code\":0,\"data\":\"%s\",\"message\":\"Success\"}", devid);
		free(want); cJSON_Delete(j); free(js); free(d); free(payload); free(uid); free(rid);
		return 200;
	}
	assert(!"unexpected url");
	return -1;
}

static void test_hash(void)
{
	assert(minareg_hash("00000001-0000-0000-0000-000000000002") == 3);
	assert(minareg_hash("ffffffff-0000-0000-ffff-ffff00000000") == 0);
	assert(minareg_hash("12345678-9abc-def0-1234-56789ABCDEF0") == (0x12345678u ^ 0x9abcdef0u ^ 0x12345678u ^ 0x9abcdef0u));
	assert(minareg_hash("bad") == 0);
	char host[64];
	int port;
	assert(!minareg_pick_broker("serverList=a:1,b:2,c:3,d:4\n", "00000001-0000-0000-0000-000000000002", host,
				    sizeof host, &port) && !strcmp(host, "d") && port == 4);
	assert(minareg_pick_broker("noList=a:1\n", "00000001-0000-0000-0000-000000000002", host, sizeof host, &port));
	char u[37], s[45];
	minareg_uuid(u);
	minareg_secret(s);
	assert(strlen(u) == 36 && u[14] == '4' && minareg_hash(u) == minareg_hash(u) && strlen(s) == 44 && s[43] == '=');
}

static void test_flow(int taken)
{
	memset(&srv, 0, sizeof srv);
	srv.taken = taken;
	unlink(idfile);
	struct config *cfg = config_load(conffile);
	struct minareg_dev dev = { .sn = "12345/A6XX67890", .mac = "AA:BB:CC:DD:EE:FF", .did = "123456789", .bssid = "" };
	struct minareg_io io = { fake, NULL };
	assert(minareg_run(cfg, "4242", &dev, &io) == 0);
	assert(srv.registers == taken + 1 && srv.binds == 1 && srv.lists == 1);
	struct stat st;
	assert(!stat(idfile, &st) && (st.st_mode & 0777) == 0600);
	struct config *id = config_load(idfile);
	assert(!strcmp(config_get(id, "device_id", ""), srv.devid));
	assert(!strcmp(config_get(id, "channel_secret", ""), srv.secret));
	static const char *const hosts[] = { "10.0.0.1", "10.0.0.2", "10.0.0.3" };
	unsigned k = minareg_hash(srv.devid) % 3;
	assert(!strcmp(config_get(id, "broker_host", ""), hosts[k]) && config_int(id, "broker_port", 0) == 1883 + (int)k);
	config_free(id);
	/* no uid: nothing happens */
	assert(minareg_run(cfg, "", &dev, &io) == -1);
	config_free(cfg);
}

int main(void)
{
	snprintf(dir, sizeof dir, "/tmp/test_minareg.XXXXXX");
	assert(mkdtemp(dir));
	snprintf(keyfile, sizeof keyfile, "%s/server.pem", dir);
	snprintf(idfile, sizeof idfile, "%s/mina.id", dir);
	snprintf(conffile, sizeof conffile, "%s/miot.conf", dir);
	server = EVP_RSA_gen(2048);
	FILE *f = fopen(keyfile, "w");
	assert(f && PEM_write_PUBKEY(f, server));
	fclose(f);
	f = fopen(conffile, "w");
	fprintf(f, "mina.server_key = %s\nmina.identity = %s\n", keyfile, idfile);
	fclose(f);
	test_hash();
	test_flow(0);
	test_flow(2);
	EVP_PKEY_free(server);
	unlink(keyfile); unlink(idfile); unlink(conffile); rmdir(dir);
	puts("test_minareg: ok");
	return 0;
}
