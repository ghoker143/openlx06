/* Bluetooth Mesh security functions (Mesh Profile 1.0.1 §3.8.2, §3.8.5-7), on OpenSSL. */
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <string.h>
#include "meshcrypto.h"

static int cmac(const uint8_t key[16], const uint8_t *m, size_t len, uint8_t out[16])
{
	static EVP_MAC *mac;
	EVP_MAC_CTX *c;
	size_t n = 0;
	int ok;
	if (!mac && !(mac = EVP_MAC_fetch(NULL, "CMAC", NULL))) return -1;
	if (!(c = EVP_MAC_CTX_new(mac))) return -1;
	OSSL_PARAM p[] = { OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_CIPHER, (char *)"AES-128-CBC", 0),
			   OSSL_PARAM_construct_end() };
	ok = EVP_MAC_init(c, key, 16, p) && EVP_MAC_update(c, m, len) && EVP_MAC_final(c, out, &n, 16) && n == 16;
	EVP_MAC_CTX_free(c);
	return ok ? 0 : -1;
}

static int ecb(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int n = 0, ok = c && EVP_EncryptInit_ex(c, EVP_aes_128_ecb(), NULL, key, NULL) &&
			EVP_CIPHER_CTX_set_padding(c, 0) && EVP_EncryptUpdate(c, out, &n, in, 16) && n == 16;
	EVP_CIPHER_CTX_free(c);
	return ok ? 0 : -1;
}

/* AES-CCM with a 13-byte nonce, no associated data */
static int ccm(int enc, const uint8_t key[16], const uint8_t nonce[13], const uint8_t *in, size_t len,
	       uint8_t *out, uint8_t *mic, size_t mic_len)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int n = 0, ok = c != NULL;
	ok = ok && EVP_CipherInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL, enc);
	ok = ok && EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_IVLEN, 13, NULL);
	ok = ok && EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_TAG, (int)mic_len, enc ? NULL : mic);
	ok = ok && EVP_CipherInit_ex(c, NULL, NULL, key, nonce, enc);
	ok = ok && EVP_CipherUpdate(c, NULL, &n, NULL, (int)len);	/* total length */
	ok = ok && EVP_CipherUpdate(c, out, &n, in, (int)len) > 0;
	if (ok && enc) ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_GET_TAG, (int)mic_len, mic) > 0;
	EVP_CIPHER_CTX_free(c);
	return ok ? 0 : -1;
}

int mesh_s1(const char *m, uint8_t out[16])
{
	static const uint8_t zero[16];
	return cmac(zero, (const uint8_t *)m, strlen(m), out);
}

int mesh_k2(const uint8_t n[16], struct mesh_netkeys *k)
{
	uint8_t salt[16], t[16], t1[16], t2[16], t3[16], b[18];
	if (mesh_s1("smk2", salt) || cmac(salt, n, 16, t)) return -1;
	b[0] = 0x00;
	b[1] = 0x01;
	if (cmac(t, b, 2, t1)) return -1;
	memcpy(b, t1, 16);
	b[16] = 0x00;
	b[17] = 0x02;
	if (cmac(t, b, 18, t2)) return -1;
	memcpy(b, t2, 16);
	b[17] = 0x03;
	if (cmac(t, b, 18, t3)) return -1;
	memcpy(k->net, n, 16);
	k->nid = t1[15] & 0x7f;
	memcpy(k->enc, t2, 16);
	memcpy(k->priv, t3, 16);
	return 0;
}

int mesh_k3(const uint8_t n[16], uint8_t network_id[8])
{
	uint8_t salt[16], t[16], k[16];
	static const uint8_t p[] = { 'i', 'd', '6', '4', 0x01 };
	if (mesh_s1("smk3", salt) || cmac(salt, n, 16, t) || cmac(t, p, sizeof p, k)) return -1;
	memcpy(network_id, k + 8, 8);
	return 0;
}

int mesh_k4(const uint8_t appkey[16], uint8_t *aid)
{
	uint8_t salt[16], t[16], k[16];
	static const uint8_t p[] = { 'i', 'd', '6', 0x01 };
	if (mesh_s1("smk4", salt) || cmac(salt, appkey, 16, t) || cmac(t, p, sizeof p, k)) return -1;
	*aid = k[15] & 0x3f;
	return 0;
}

int mesh_beacon_key(const uint8_t n[16], uint8_t beacon_key[16])
{
	uint8_t salt[16], t[16];
	static const uint8_t p[] = { 'i', 'd', '1', '2', '8', 0x01 };
	if (mesh_s1("nkbk", salt) || cmac(salt, n, 16, t) || cmac(t, p, sizeof p, beacon_key)) return -1;
	return 0;
}

int mesh_beacon_verify(const uint8_t n[16], const uint8_t *beacon, size_t len, int *flags, uint32_t *iv)
{
	uint8_t nid[8], key[16], auth[16];
	if (len < 22 || beacon[0] != 0x01) return -1;
	if (mesh_k3(n, nid) || memcmp(beacon + 2, nid, 8)) return -1;
	if (mesh_beacon_key(n, key) || cmac(key, beacon + 1, 13, auth) || memcmp(beacon + 14, auth, 8)) return -1;
	if (flags) *flags = beacon[1];
	if (iv) *iv = (uint32_t)beacon[10] << 24 | (uint32_t)beacon[11] << 16 | (uint32_t)beacon[12] << 8 | beacon[13];
	return 0;
}

static void put_be32(uint8_t *p, uint32_t v);

int mesh_beacon_build(const uint8_t n[16], int flags, uint32_t iv, uint8_t out[22])
{
	uint8_t key[16], auth[16];
	out[0] = 0x01;
	out[1] = (uint8_t)flags;
	if (mesh_k3(n, out + 2) || mesh_beacon_key(n, key)) return -1;
	put_be32(out + 10, iv);
	if (cmac(key, out + 1, 13, auth)) return -1;
	memcpy(out + 14, auth, 8);
	return 0;
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* PECB = e(PrivacyKey, 0x0000000000 || IV Index || Privacy Random) */
static int pecb(const struct mesh_netkeys *k, uint32_t iv, const uint8_t random7[7], uint8_t out[16])
{
	uint8_t b[16] = { 0 };
	put_be32(b + 5, iv);
	memcpy(b + 9, random7, 7);
	return ecb(k->priv, b, out);
}

int mesh_net_decode(const struct mesh_netkeys *k, uint32_t iv_index, const uint8_t *pdu, size_t len,
		    struct mesh_net *out)
{
	uint8_t p[16], hdr[6], nonce[13], plain[32];
	if (len < 14 || len > 29 || (pdu[0] & 0x7f) != k->nid) return -1;
	/* the IVI bit selects the current or the previous IV index */
	uint32_t iv = (pdu[0] >> 7) == (iv_index & 1) ? iv_index : iv_index ? iv_index - 1 : 0;
	if ((pdu[0] >> 7) != (iv_index & 1) && !iv_index) return -1;
	if (pecb(k, iv, pdu + 7, p)) return -1;
	for (int i = 0; i < 6; i++) hdr[i] = pdu[1 + i] ^ p[i];
	int ctl = hdr[0] >> 7;
	size_t mic = ctl ? 8 : 4;
	if (len < 7 + 2 + 1 + mic) return -1;
	nonce[0] = 0x00;
	memcpy(nonce + 1, hdr, 6);	/* CTL|TTL, SEQ, SRC */
	nonce[7] = nonce[8] = 0;
	put_be32(nonce + 9, iv);
	size_t elen = len - 7 - mic;
	uint8_t tag[8];
	memcpy(tag, pdu + len - mic, mic);
	if (ccm(0, k->enc, nonce, pdu + 7, elen, plain, tag, mic)) return -1;
	out->ctl = ctl;
	out->ttl = hdr[0] & 0x7f;
	out->seq = (uint32_t)hdr[1] << 16 | (uint32_t)hdr[2] << 8 | hdr[3];
	out->src = (uint16_t)(hdr[4] << 8 | hdr[5]);
	out->dst = (uint16_t)(plain[0] << 8 | plain[1]);
	out->len = elen - 2;
	memcpy(out->transport, plain + 2, out->len);
	out->iv = iv;
	return 0;
}

int mesh_net_encode(const struct mesh_netkeys *k, const struct mesh_net *n, uint8_t *pdu, size_t cap)
{
	uint8_t nonce[13], plain[32], p[16], hdr[6];
	size_t mic = n->ctl ? 8 : 4, total = 9 + n->len + mic;
	if (n->len > 16 || total > cap || total > 29) return -1;
	hdr[0] = (uint8_t)(n->ctl << 7 | (n->ttl & 0x7f));
	hdr[1] = (uint8_t)(n->seq >> 16);
	hdr[2] = (uint8_t)(n->seq >> 8);
	hdr[3] = (uint8_t)n->seq;
	hdr[4] = (uint8_t)(n->src >> 8);
	hdr[5] = (uint8_t)n->src;
	nonce[0] = 0x00;
	memcpy(nonce + 1, hdr, 6);
	nonce[7] = nonce[8] = 0;
	put_be32(nonce + 9, n->iv);
	plain[0] = (uint8_t)(n->dst >> 8);
	plain[1] = (uint8_t)n->dst;
	memcpy(plain + 2, n->transport, n->len);
	pdu[0] = (uint8_t)((n->iv & 1) << 7 | k->nid);
	if (ccm(1, k->enc, nonce, plain, 2 + n->len, pdu + 7, pdu + 9 + n->len, mic)) return -1;
	if (pecb(k, n->iv, pdu + 7, p)) return -1;
	for (int i = 0; i < 6; i++) pdu[1 + i] = hdr[i] ^ p[i];
	return (int)total;
}

static void app_nonce(uint8_t nonce[13], int szmic, uint32_t seq, uint16_t src, uint16_t dst, uint32_t iv)
{
	nonce[0] = 0x01;
	nonce[1] = (uint8_t)(szmic << 7);
	nonce[2] = (uint8_t)(seq >> 16);
	nonce[3] = (uint8_t)(seq >> 8);
	nonce[4] = (uint8_t)seq;
	nonce[5] = (uint8_t)(src >> 8);
	nonce[6] = (uint8_t)src;
	nonce[7] = (uint8_t)(dst >> 8);
	nonce[8] = (uint8_t)dst;
	put_be32(nonce + 9, iv);
}

int mesh_app_decrypt(const uint8_t appkey[16], int szmic, uint32_t seq, uint16_t src, uint16_t dst, uint32_t iv,
		     const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t nonce[13], tag[8];
	size_t mic = szmic ? 8 : 4;
	if (len <= mic) return -1;
	app_nonce(nonce, szmic, seq, src, dst, iv);
	memcpy(tag, in + len - mic, mic);
	return ccm(0, appkey, nonce, in, len - mic, out, tag, mic) ? -1 : (int)(len - mic);
}

int mesh_app_encrypt(const uint8_t appkey[16], int szmic, uint32_t seq, uint16_t src, uint16_t dst, uint32_t iv,
		     const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t nonce[13];
	size_t mic = szmic ? 8 : 4;
	app_nonce(nonce, szmic, seq, src, dst, iv);
	return ccm(1, appkey, nonce, in, len, out, out + len, mic) ? -1 : (int)(len + mic);
}
