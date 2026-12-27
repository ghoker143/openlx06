/*
 * lx06-oobe: the stock Wi-Fi provisioning server, run on the setup access point (S45wifi oobe).
 *
 * Mi Home talks miIO over UDP 54321:
 *   - 32-byte hello (id all 0xff) -> the reply carries the 16-byte LAN token in its checksum field (the stock
 *     client does this only while provisioning, "Probe enable"); every other packet is AES-128-CBC with
 *     key = md5(token), iv = md5(key || token) and checksum md5(header with token || payload).
 *   - miIO.handshake type 1 (hello: model, sn, ecdh modes/curves/sign suites, 16-byte random), type 2 (ECDH):
 *     session key = HKDF-SHA256(salt = hex(token), ikm = shared x, 16 bytes); the device answers with its
 *     public key, sign = HMAC-SHA256(session key, its public key) and an encrypted extent holding a second
 *     public key for optional "extents" in config_router_safe.
 *   - miIO.config_router_safe {data, sign[, extents]}: data = AES-128-CBC(session key, iv 0, PKCS#7 JSON),
 *     sign = HMAC-SHA256(session key, data); or the legacy miIO.config_router with the parameters in clear.
 *     Parameters: ssid, passwd, uid, bind_key, country_domain, tz, gmt_offset, config_type, ...
 * On a router configuration it answers ["ok"], writes the Wi-Fi configuration and the pending bind
 * (lx06-miot reports bindkey in _otc.info after the next login) and exits 0; exit 2 on timeout.
 *
 * -P claims a made-up device (random did and token) and only records what the app sent (0600, -r file):
 * nothing of the real identity or Wi-Fi configuration is touched. Secrets are never logged.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>

#include "backend.h"
#include "ble_wifi.h"
#include "pending.h"

#define PORT 54321
#define MAXPKT 4096

static struct {
	const char *ifname, *wifi_conf, *bind_file, *record;
	int pseudo, use_syslog, verbose;
	uint64_t did;
	unsigned char token[16];
	char token_hex[33], model[64], sn[64], mac[18];
	/* handshake state */
	unsigned char hs_random[16], session[16], ext_pub[160];
	size_t ext_pub_len;
	EVP_PKEY *ext_key;
	int have_session, curve;
	time_t started;
} g;

static void logm(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (g.use_syslog) vsyslog(LOG_INFO, fmt, ap);
	else { vfprintf(stderr, fmt, ap); fputc('\n', stderr); }
	va_end(ap);
}

/* ---- small crypto helpers ---- */

static void md5(const void *a, size_t an, const void *b, size_t bn, unsigned char out[16])
{
	EVP_MD_CTX *c = EVP_MD_CTX_new();
	unsigned n = 16;
	EVP_DigestInit_ex(c, EVP_md5(), NULL);
	EVP_DigestUpdate(c, a, an);
	if (b) EVP_DigestUpdate(c, b, bn);
	EVP_DigestFinal_ex(c, out, &n);
	EVP_MD_CTX_free(c);
}

/* AES-128-CBC with PKCS#7; returns the output length or -1 */
static int aes_cbc(int enc, const unsigned char key[16], const unsigned char iv[16], const unsigned char *in,
		   int n, unsigned char *out)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int l1 = 0, l2 = 0, ok = c && EVP_CipherInit_ex(c, EVP_aes_128_cbc(), NULL, key, iv, enc) &&
			       EVP_CipherUpdate(c, out, &l1, in, n) && EVP_CipherFinal_ex(c, out + l1, &l2);
	EVP_CIPHER_CTX_free(c);
	return ok ? l1 + l2 : -1;
}

static void hmac256(const unsigned char *key, int kn, const unsigned char *d, size_t n, unsigned char out[32])
{
	unsigned len = 32;
	HMAC(EVP_sha256(), key, kn, d, n, out, &len);
}

static char *b64(const unsigned char *d, int n)
{
	char *s = malloc((size_t)(4 * ((n + 2) / 3) + 1));
	if (s) EVP_EncodeBlock((unsigned char *)s, d, n);
	return s;
}

/* base64 decode; returns length or -1 */
static int unb64(const char *s, unsigned char *out, int max)
{
	int n = (int)strlen(s);
	if (n % 4 || 3 * (n / 4) > max + 2) return -1;
	unsigned char *tmp = malloc((size_t)(3 * (n / 4) + 1));
	if (!tmp) return -1;
	int r = EVP_DecodeBlock(tmp, (const unsigned char *)s, n);
	if (r >= 0) {
		if (n && s[n - 1] == '=') r--;
		if (n > 1 && s[n - 2] == '=') r--;
		if (r > max) r = -1;
		else memcpy(out, tmp, (size_t)r);
	}
	free(tmp);
	return r;
}

static const char *curve_name(int suite)
{
	return suite == 3 ? "P-256" : suite == 4 ? "P-384" : NULL;
}

static EVP_PKEY *ec_gen(int suite, unsigned char *pub, size_t *pub_len)
{
	EVP_PKEY *k = EVP_PKEY_Q_keygen(NULL, NULL, "EC", curve_name(suite));
	if (k && !EVP_PKEY_get_octet_string_param(k, OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, pub, *pub_len, pub_len)) {
		EVP_PKEY_free(k);
		k = NULL;
	}
	return k;
}

/* ECDH with the peer's uncompressed point, then the stock KDF: HKDF-SHA256(salt = hex token, 16 bytes) */
static int ec_session(EVP_PKEY *mine, int suite, const unsigned char *peer, size_t pn, unsigned char key[16])
{
	unsigned char secret[128];
	size_t sn = sizeof secret;
	int ok = 0;
	EVP_PKEY *pk = NULL;
	EVP_PKEY_CTX *pc = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL), *dc = NULL, *kc = NULL;
	OSSL_PARAM p[] = {
		OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, (char *)curve_name(suite), 0),
		OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, (void *)peer, pn),
		OSSL_PARAM_construct_end(),
	};
	if (pc && EVP_PKEY_fromdata_init(pc) > 0 && EVP_PKEY_fromdata(pc, &pk, EVP_PKEY_PUBLIC_KEY, p) > 0 &&
	    (dc = EVP_PKEY_CTX_new(mine, NULL)) && EVP_PKEY_derive_init(dc) > 0 &&
	    EVP_PKEY_derive_set_peer(dc, pk) > 0 && EVP_PKEY_derive(dc, secret, &sn) > 0 &&
	    (kc = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL)) && EVP_PKEY_derive_init(kc) > 0 &&
	    EVP_PKEY_CTX_set_hkdf_md(kc, EVP_sha256()) > 0 &&
	    EVP_PKEY_CTX_set1_hkdf_salt(kc, (unsigned char *)g.token_hex, 32) > 0 &&
	    EVP_PKEY_CTX_set1_hkdf_key(kc, secret, (int)sn) > 0) {
		size_t kn = 16;
		ok = EVP_PKEY_derive(kc, key, &kn) > 0 && kn == 16;
	}
	OPENSSL_cleanse(secret, sizeof secret);
	EVP_PKEY_CTX_free(kc);
	EVP_PKEY_CTX_free(dc);
	EVP_PKEY_CTX_free(pc);
	EVP_PKEY_free(pk);
	return ok ? 0 : -1;
}

/* ---- results ---- */

static int write_file(const char *path, const char *text)
{
	char tmp[512];
	snprintf(tmp, sizeof tmp, "%s.new", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	size_t n = strlen(text);
	int ok = write(fd, text, n) == (ssize_t)n && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}

static const char *jstr(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int printable(const char *s)
{
	for (; *s; s++)
		if ((unsigned char)*s < 0x20 || *s == 0x7f) return 0;
	return 1;
}

/* wpa_supplicant configuration for the router; the SSID in hex so any byte is safe */
static char *wpa_conf(const char *ssid, const char *pass)
{
	size_t sl = strlen(ssid), pl = pass ? strlen(pass) : 0;
	char *s = malloc(512 + 2 * sl + pl);
	if (!s) return NULL;
	int n = sprintf(s, "ctrl_interface=/var/run/wpa_supplicant\n\nnetwork={\n\tssid=");
	for (size_t i = 0; i < sl; i++) n += sprintf(s + n, "%02x", (unsigned char)ssid[i]);
	n += sprintf(s + n, "\n\tscan_ssid=1\n");
	if (!pl) n += sprintf(s + n, "\tkey_mgmt=NONE\n");
	else if (pl == 64 && strspn(pass, "0123456789abcdefABCDEF") == 64)
		n += sprintf(s + n, "\tkey_mgmt=WPA-PSK\n\tpsk=%s\n", pass);
	else
		n += sprintf(s + n, "\tkey_mgmt=WPA-PSK SAE\n\tieee80211w=1\n\tpsk=\"%s\"\n\tsae_password=\"%s\"\n", pass, pass);
	sprintf(s + n, "}\n");
	return s;
}

/* the router configuration from the app: record it (-P) or apply it. 0 = accepted */
static int apply(const cJSON *params, const char *how)
{
	const char *ssid = jstr(params, "ssid"), *pass = jstr(params, "passwd");
	char keys[512] = "";
	for (const cJSON *i = params ? params->child : NULL; i; i = i->next)
		if (i->string && strlen(keys) + strlen(i->string) + 2 < sizeof keys)
			strcat(strcat(keys, *keys ? "," : ""), i->string);
	logm("oobe: %s with %s", how, keys);
	if (!ssid || !*ssid || strlen(ssid) > 32 || (pass && (strlen(pass) > 64 || !printable(pass)))) {
		logm("oobe: no usable ssid/passwd");
		return -1;
	}
	if (pass && *pass && strlen(pass) < 8) {
		logm("oobe: passphrase shorter than 8");
		return -1;
	}
	char *text = cJSON_PrintUnformatted(params);
	int rc = -1;
	if (g.pseudo) {
		rc = text ? write_file(g.record, text) : -1;
		logm(rc ? "oobe: cannot record to %s" : "oobe: recorded to %s", g.record);
	} else {
		char *w = wpa_conf(ssid, pass);
		cJSON *b = cJSON_CreateObject();
		static const char *const bind_keys[] = { "bind_key", "uid", "country_domain", "tz", "gmt_offset",
							 "config_type", NULL };
		for (int i = 0; bind_keys[i]; i++) {
			const cJSON *v = cJSON_GetObjectItemCaseSensitive(params, bind_keys[i]);
			if (v) cJSON_AddItemToObject(b, bind_keys[i], cJSON_Duplicate(v, 1));
		}
		bind_stamp(b, time(NULL));
		char *bt = cJSON_PrintUnformatted(b);
		rc = w && bt && !write_file(g.wifi_conf, w) && !write_file(g.bind_file, bt) ? 0 : -1;
		if (rc) logm("oobe: cannot write %s / %s: %s", g.wifi_conf, g.bind_file, strerror(errno));
		const char *dom = jstr(params, "country_domain");
		if (dom && *dom && strcmp(dom, "cn"))
			logm("oobe: country_domain %s (lx06-miot talks to the cn servers)", dom);
		free(w);
		free(bt);
		cJSON_Delete(b);
	}
	free(text);
	return rc;
}

/* ---- miIO methods ---- */

static cJSON *error(int code, const char *msg)
{
	cJSON *e = cJSON_CreateObject();
	cJSON_AddNumberToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", msg);
	return e;
}

static cJSON *ok(void)
{
	cJSON *r = cJSON_CreateArray();
	cJSON_AddItemToArray(r, cJSON_CreateString("ok"));
	return r;
}

static cJSON *m_info(void)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "life", (double)(time(NULL) - g.started));
	cJSON_AddStringToObject(r, "model", g.model);
	cJSON_AddStringToObject(r, "token", g.token_hex);
	cJSON_AddNumberToObject(r, "ipflag", 1);
	cJSON_AddStringToObject(r, "miio_ver", "0.1.0");
	cJSON_AddStringToObject(r, "mac", g.mac);
	cJSON_AddStringToObject(r, "fw_ver", "1.94.13");
	cJSON_AddStringToObject(r, "hw_ver", "Linux");
	cJSON_AddStringToObject(r, "miio_client_ver", "4.3.9");
	cJSON_AddNumberToObject(r, "uid", 0);
	cJSON *ap = cJSON_AddObjectToObject(r, "ap");
	cJSON_AddStringToObject(ap, "ssid", "");
	cJSON_AddStringToObject(ap, "bssid", "");
	cJSON_AddNumberToObject(ap, "rssi", 0);
	cJSON *n = cJSON_AddObjectToObject(r, "netif");
	cJSON_AddStringToObject(n, "localIp", "10.0.0.1");
	cJSON_AddStringToObject(n, "mask", "255.255.255.0");
	cJSON_AddStringToObject(n, "gw", "10.0.0.1");
	return r;
}

static cJSON *hs_hello(void)
{
	RAND_bytes(g.hs_random, sizeof g.hs_random);
	g.have_session = 0;
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "type", 1);
	cJSON_AddStringToObject(r, "version", "1.2");
	cJSON *info = cJSON_AddObjectToObject(r, "info");
	cJSON_AddStringToObject(info, "model", g.model);
	if (*g.sn) cJSON_AddStringToObject(info, "sn", g.sn);
	cJSON *e = cJSON_AddObjectToObject(r, "ecdh");
	cJSON *modes = cJSON_AddArrayToObject(e, "modes");
	cJSON_AddItemToArray(modes, cJSON_CreateNumber(0));	/* no OOB: the speaker has no pincode */
	char *rnd = b64(g.hs_random, 16);
	cJSON_AddStringToObject(e, "random", rnd ? rnd : "");
	free(rnd);
	cJSON *cs = cJSON_AddArrayToObject(e, "curve_suites");
	cJSON_AddItemToArray(cs, cJSON_CreateNumber(3));
	cJSON_AddItemToArray(cs, cJSON_CreateNumber(4));
	cJSON *ss = cJSON_AddArrayToObject(e, "sign_suites");
	cJSON_AddItemToArray(ss, cJSON_CreateNumber(1));	/* HMAC-SHA256 (no security chip) */
	return r;
}

static cJSON *hs_ecdh(const cJSON *params, cJSON **err)
{
	const cJSON *e = cJSON_GetObjectItemCaseSensitive(params, "ecdh");
	const cJSON *mode = cJSON_GetObjectItemCaseSensitive(e, "mode"),
		    *curve = cJSON_GetObjectItemCaseSensitive(e, "curve_suite"),
		    *sign = cJSON_GetObjectItemCaseSensitive(e, "sign_suite");
	const char *peer_b64 = jstr(e, "public_key");
	if (!e || !cJSON_IsNumber(curve) || !curve_name(curve->valueint) || !cJSON_IsNumber(sign) || !peer_b64) {
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	if (cJSON_IsNumber(mode) && mode->valueint != 0) {
		logm("oobe: ecdh mode %d not offered", mode->valueint);
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	if (sign->valueint != 1) {
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	unsigned char peer[160], pub[160];
	size_t pub_len = sizeof pub;
	int pn = unb64(peer_b64, peer, sizeof peer);
	EVP_PKEY *k = pn > 0 ? ec_gen(curve->valueint, pub, &pub_len) : NULL;
	if (!k || ec_session(k, curve->valueint, peer, (size_t)pn, g.session)) {
		EVP_PKEY_free(k);
		logm("oobe: ecdh failed");
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	EVP_PKEY_free(k);
	g.have_session = 1;
	g.curve = curve->valueint;
	/* second key pair for "extents" */
	EVP_PKEY_free(g.ext_key);
	g.ext_pub_len = sizeof g.ext_pub;
	g.ext_key = ec_gen(g.curve, g.ext_pub, &g.ext_pub_len);

	unsigned char mac[32], zero[16] = { 0 }, ct[512];
	hmac256(g.session, 16, pub, pub_len, mac);
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "type", 2);
	cJSON *o = cJSON_AddObjectToObject(r, "ecdh");
	char *s = b64(pub, (int)pub_len);
	cJSON_AddStringToObject(o, "public_key", s ? s : "");
	free(s);
	s = b64(mac, 32);
	cJSON_AddStringToObject(o, "sign", s ? s : "");
	free(s);
	if (g.ext_key) {
		char *ep = b64(g.ext_pub, (int)g.ext_pub_len), ext[400];
		snprintf(ext, sizeof ext, "{\"public_key\":\"%s\"}", ep ? ep : "");
		free(ep);
		int n = aes_cbc(1, g.session, zero, (unsigned char *)ext, (int)strlen(ext), ct);
		if (n > 0 && (s = b64(ct, n))) {
			cJSON_AddStringToObject(o, "extent", s);
			free(s);
		}
	}
	return r;
}

static cJSON *m_handshake(const cJSON *params, cJSON **err)
{
	const cJSON *t = cJSON_GetObjectItemCaseSensitive(params, "type");
	int type = cJSON_IsNumber(t) ? t->valueint : 0;
	logm("oobe: handshake type %d", type);
	if (type == 1) return hs_hello();
	if (type == 2) return hs_ecdh(params, err);
	*err = error(-32602, "Invalid param.");	/* type 3 = OOB steps, not offered */
	return NULL;
}

/* base64 data + sign (HMAC-SHA256 over the ciphertext) -> decrypted JSON object or NULL */
static cJSON *safe_open(const unsigned char key[16], const char *data, const char *sign)
{
	int n = data ? (int)strlen(data) : 0;
	unsigned char *ct = n ? malloc((size_t)n) : NULL, *pt = n ? malloc((size_t)n + 16) : NULL;
	unsigned char want[32], mac[32], zero[16] = { 0 };
	cJSON *r = NULL;
	int cn = ct ? unb64(data, ct, n) : -1;
	if (cn > 0 && sign && unb64(sign, want, 32) == 32) {
		hmac256(key, 16, ct, (size_t)cn, mac);
		if (CRYPTO_memcmp(mac, want, 32)) {
			logm("oobe: config sign invalid");
		} else {
			int pn = aes_cbc(0, key, zero, ct, cn, pt);
			if (pn > 0) {
				pt[pn] = 0;
				r = cJSON_Parse((char *)pt);
				OPENSSL_cleanse(pt, (size_t)pn);
			}
			if (!r) logm("oobe: config does not decrypt");
		}
	}
	free(ct);
	free(pt);
	return r;
}

static cJSON *m_config_safe(const cJSON *params, cJSON **err, int *done)
{
	if (!g.have_session) {
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	cJSON *cfg = safe_open(g.session, jstr(params, "data"), jstr(params, "sign"));
	if (!cJSON_IsObject(cfg)) {
		cJSON_Delete(cfg);
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	const cJSON *x = cJSON_GetObjectItemCaseSensitive(params, "extents");
	const char *xpub = jstr(x, "public_key");
	if (x && xpub && g.ext_key) {	/* extra fields under a second key */
		unsigned char peer[160], k2[16];
		int pn = unb64(xpub, peer, sizeof peer);
		cJSON *more = pn > 0 && !ec_session(g.ext_key, g.curve, peer, (size_t)pn, k2)
				      ? safe_open(k2, jstr(x, "data"), jstr(x, "sign"))
				      : NULL;
		OPENSSL_cleanse(k2, sizeof k2);
		for (cJSON *i = more ? more->child : NULL; i; i = i->next)
			if (i->string && !cJSON_GetObjectItemCaseSensitive(cfg, i->string))
				cJSON_AddItemToObject(cfg, i->string, cJSON_Duplicate(i, 1));
		if (!more) logm("oobe: extents not usable");
		cJSON_Delete(more);
	}
	int rc = apply(cfg, "config_router_safe");
	cJSON_Delete(cfg);
	if (rc) {
		*err = error(-32602, "Invalid param.");
		return NULL;
	}
	*done = 1;
	return ok();
}

static cJSON *dispatch(const char *method, const cJSON *params, cJSON **err, int *done)
{
	if (!strcmp(method, "miIO.info")) return m_info();
	if (!strcmp(method, "miIO.handshake")) return m_handshake(params, err);
	if (!strcmp(method, "miIO.config_router_safe")) return m_config_safe(params, err, done);
	if (!strcmp(method, "miIO.config_router")) {
		if (apply(params, "config_router")) {
			*err = error(-32602, "Invalid param.");
			return NULL;
		}
		*done = 1;
		return ok();
	}
	/* the app sends stop_diag_mode right after config_router */
	if (!strcmp(method, "miIO.config_tz") || !strcmp(method, "miIO.stop_diag_mode")) return ok();
	logm("oobe: method %s not implemented", method);
	*err = error(-32601, "Method not found.");
	return NULL;
}

/* ---- packets ---- */

static void put_header(unsigned char *p, size_t len)
{
	p[0] = 0x21, p[1] = 0x31, p[2] = (unsigned char)(len >> 8), p[3] = (unsigned char)len;
	for (int i = 0; i < 8; i++) p[4 + i] = (unsigned char)(g.did >> (56 - 8 * i));
	uint32_t st = (uint32_t)(time(NULL) - g.started + 1);
	p[12] = (unsigned char)(st >> 24), p[13] = (unsigned char)(st >> 16), p[14] = (unsigned char)(st >> 8),
	p[15] = (unsigned char)st;
}

static void keys(unsigned char key[16], unsigned char iv[16])
{
	md5(g.token, 16, NULL, 0, key);
	md5(key, 16, g.token, 16, iv);
}

static void reply(int fd, const struct sockaddr_in *to, cJSON *msg)
{
	char *js = cJSON_PrintUnformatted(msg);
	if (!js) return;
	size_t n = strlen(js);
	unsigned char key[16], iv[16], *pkt = malloc(32 + n + 16);
	if (pkt) {
		keys(key, iv);
		int cn = aes_cbc(1, key, iv, (unsigned char *)js, (int)n + 1 /* trailing NUL, as miIO devices send */,
				 pkt + 32);
		if (cn > 0) {
			put_header(pkt, 32 + (size_t)cn);
			memcpy(pkt + 16, g.token, 16);
			unsigned char sum[16];
			md5(pkt, 32 + (size_t)cn, NULL, 0, sum);
			memcpy(pkt + 16, sum, 16);
			sendto(fd, pkt, 32 + (size_t)cn, 0, (const struct sockaddr *)to, sizeof *to);
		}
		free(pkt);
	}
	free(js);
}

/* returns 1 once the router configuration was accepted */
static int packet(int fd, unsigned char *p, ssize_t n, const struct sockaddr_in *from)
{
	if (n < 32 || p[0] != 0x21 || p[1] != 0x31 || ((p[2] << 8) | p[3]) != n) return 0;
	if (n == 32) {
		int hello = 1;
		for (int i = 4; i < 32; i++) hello &= p[i] == 0xff;
		if (!hello) return 0;
		unsigned char r[32];
		put_header(r, 32);
		memcpy(r + 16, g.token, 16);	/* the token in clear: provisioning only */
		sendto(fd, r, 32, 0, (const struct sockaddr *)from, sizeof *from);
		if (g.verbose) logm("oobe: hello from %s", inet_ntoa(from->sin_addr));
		return 0;
	}
	unsigned char sum[16], want[16], key[16], iv[16];
	memcpy(want, p + 16, 16);
	memcpy(p + 16, g.token, 16);
	md5(p, (size_t)n, NULL, 0, sum);
	if (memcmp(sum, want, 16)) {
		logm("oobe: packet from %s with a bad checksum", inet_ntoa(from->sin_addr));
		return 0;
	}
	keys(key, iv);
	unsigned char *pt = malloc((size_t)n);
	int pn = pt ? aes_cbc(0, key, iv, p + 32, (int)n - 32, pt) : -1;
	cJSON *req = NULL;
	if (pn > 0) {
		pt[pn] = 0;
		req = cJSON_Parse((char *)pt);
		OPENSSL_cleanse(pt, (size_t)pn);
	}
	free(pt);
	const char *method = jstr(req, "method");
	const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "id");
	int done = 0;
	if (method && cJSON_IsNumber(id)) {
		if (g.verbose) logm("oobe: %s from %s", method, inet_ntoa(from->sin_addr));
		cJSON *err = NULL, *res = dispatch(method, cJSON_GetObjectItemCaseSensitive(req, "params"), &err, &done);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		if (res) cJSON_AddItemToObject(r, "result", res);
		else cJSON_AddItemToObject(r, "error", err ? err : error(-32603, "sys undefined error."));
		reply(fd, from, r);
		cJSON_Delete(r);
	} else {
		logm("oobe: undecodable request from %s", inet_ntoa(from->sin_addr));
	}
	cJSON_Delete(req);
	return done;
}

/* ---- identity ---- */

static int unhex(const char *s, unsigned char *out, size_t n)
{
	if (strlen(s) != 2 * n) return -1;
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
		out[i] = (unsigned char)v;
	}
	return 0;
}

static int identity(const char *conf_path)
{
	struct config *cfg = config_load(conf_path);
	struct config *id = config_load(config_get(cfg, "ot.identity", "/data/lx06/ot.id"));
	struct config *aid = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	snprintf(g.model, sizeof g.model, "%s", config_get(id, "model", "xiaomi.wifispeaker.lx06"));
	FILE *f = fopen("/sys/class/net/wlan0/address", "r");
	if (f) {
		if (fgets(g.mac, sizeof g.mac, f)) g.mac[strcspn(g.mac, "\n")] = 0;
		fclose(f);
	}
	for (char *p = g.mac; *p; p++)
		if (*p >= 'a' && *p <= 'f') *p -= 32;
	int rc = 0;
	if (g.pseudo) {
		uint32_t r;
		RAND_bytes((unsigned char *)&r, sizeof r);
		g.did = 100000000u + r % 900000000u;
		RAND_bytes(g.token, 16);
	} else {
		const char *did = config_get(id, "did", ""), *tok = config_get(id, "token", "");
		char *end;
		g.did = strtoull(did, &end, 10);
		snprintf(g.sn, sizeof g.sn, "%s", config_get(aid, "sn", ""));
		if (!*did || *end || unhex(tok, g.token, 16)) {
			logm("oobe: identity needs did and the 32-hex-digit token");
			rc = -1;
		}
	}
	for (int i = 0; i < 16; i++) sprintf(g.token_hex + 2 * i, "%02x", g.token[i]);
	config_free(aid);
	config_free(id);
	config_free(cfg);
	return rc;
}

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

/* Keep ATT connected while the Wi-Fi script switches from AP to station.
 * 3 = station up, 4 = re-enter setup. No credentials on the command line. */
static int ble_join(struct ble_wifi *ble)
{
	pid_t pid = fork();
	if (pid == 0) {
		if (setpgid(0, 0)) _exit(127);
		execl("/etc/init.d/S45wifi", "S45wifi", "ble-join", (char *)NULL);
		_exit(127);
	}
	int status, code = 1;
	if (pid > 0) {
		/* Own only this helper's process group; station/miot daemons detach. */
		setpgid(pid, pid);
		for (;;) {
			pid_t r = waitpid(pid, &status, WNOHANG);
			if (r == pid) { if (WIFEXITED(status)) code = WEXITSTATUS(status); break; }
			if (r < 0 && errno != EINTR) break;
			if (stop) kill(-pid, SIGTERM);
			struct pollfd p = { .fd = ble_wifi_fd(ble), .events = POLLIN };
			if (poll(&p, 1, 200) >= 0) cJSON_Delete(ble_wifi_read(ble, p.revents));
		}
	}
	ble_wifi_result(ble, code ? 1 : 0, g.did);
	poll(NULL, 0, 500);
	/* A missing cloud acknowledgement must not tear down a working station. */
	return code == 0 || code == 2 ? 3 : 4;
}

static time_t elapsed(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

int main(int argc, char **argv)
{
	const char *conf = "/etc/lx06/miot.conf", *ble_key = NULL;
	int timeout = 900, port = PORT, opt;
	g.ifname = "wlan0";
	g.wifi_conf = "/data/etc/wpa_supplicant.conf";
	g.bind_file = "/data/lx06/bind.pending";
	g.record = "/tmp/lx06-oobe.json";
	while ((opt = getopt(argc, argv, "c:i:p:t:w:b:r:B:PLv")) != -1) {
		switch (opt) {
		case 'c': conf = optarg; break;
		case 'i': g.ifname = optarg; break;
		case 'p': port = atoi(optarg); break;
		case 't': timeout = atoi(optarg); break;
		case 'w': g.wifi_conf = optarg; break;
		case 'b': g.bind_file = optarg; break;
		case 'r': g.record = optarg; break;
		case 'B': ble_key = optarg; break;
		case 'P': g.pseudo = 1; break;
		case 'L': g.use_syslog = 1; break;
		case 'v': g.verbose = 1; break;
		default:
			fprintf(stderr,
				"usage: %s [-c miot.conf] [-i ifname|\"\"] [-p port] [-t seconds] [-w wpa.conf] [-b bind.pending]\n"
				"          [-B BLE public key] [-P (made-up device, record to -r file)] [-L] [-v]\n", argv[0]);
			return 1;
		}
	}
	if (g.use_syslog) openlog("lx06-oobe", 0, LOG_DAEMON);
	g.started = time(NULL);
	if (identity(conf)) return 1;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), one = 1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY) };
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (*g.ifname) setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, g.ifname, (socklen_t)strlen(g.ifname));
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a)) {
		logm("oobe: cannot listen on %d: %s", port, strerror(errno));
		return 1;
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	logm("oobe: waiting for the app on %s:%d (%s, %d s)", *g.ifname ? g.ifname : "*", port, g.pseudo ? "made-up device" : g.model,
	     timeout);
	struct ble_wifi *ble = ble_key && !g.pseudo ? ble_wifi_open(ble_key, g.sn) : NULL;
	if (ble_key) logm(ble ? "oobe: BLE ready" : "oobe: BLE unavailable, continuing with AP");
	int joined = 0;
	time_t deadline = elapsed() + timeout, linger = 0;
	unsigned char *buf = malloc(MAXPKT);
	while (!stop && buf) {
		time_t now = elapsed();
		if (linger ? now >= linger : now >= deadline) break;
		struct pollfd p[] = { { fd, POLLIN, 0 }, { ble_wifi_fd(ble), POLLIN, 0 } };
		if (poll(p, 2, 1000) < 0) continue;
		cJSON *cfg = ble_wifi_read(ble, p[1].revents);
		if (cfg) {
			int rc = apply(cfg, "BLE");
			cJSON_Delete(cfg);
			if (!rc) { joined = ble_join(ble); break; }
			ble_wifi_result(ble, 1, 0);
		}
		if (!(p[0].revents & POLLIN)) continue;
		struct sockaddr_in from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(fd, buf, MAXPKT, 0, (struct sockaddr *)&from, &fl);
		if (n > 0 && packet(fd, buf, n, &from) && !linger) {
			ble_wifi_close(ble);
			ble = NULL;
			linger = elapsed() + 2;	/* let the ack go out */
		}
	}
	ble_wifi_close(ble);
	free(buf);
	close(fd);
	EVP_PKEY_free(g.ext_key);
	OPENSSL_cleanse(g.session, sizeof g.session);
	if (joined) return joined;
	if (linger) {
		logm("oobe: configured");
		return 0;
	}
	logm(stop ? "oobe: stopped" : "oobe: timed out");
	return 2;
}
