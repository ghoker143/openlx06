/* Bluetooth Mesh security (Mesh Profile 1.0.1 §3.8): key derivation, network and upper transport layers. */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct mesh_netkeys {
	uint8_t net[16], enc[16], priv[16];
	uint8_t nid;
};

int mesh_s1(const char *m, uint8_t out[16]);
int mesh_k2(const uint8_t n[16], struct mesh_netkeys *k);	/* master credentials (P = 0x00) */
int mesh_k3(const uint8_t n[16], uint8_t network_id[8]);
int mesh_k4(const uint8_t appkey[16], uint8_t *aid);
int mesh_beacon_key(const uint8_t n[16], uint8_t beacon_key[16]);
/* verify a 22-byte Secure Network Beacon: 0 = ok, sets flags and IV Index */
int mesh_beacon_verify(const uint8_t n[16], const uint8_t *beacon, size_t len, int *flags, uint32_t *iv);
/* build the 22-byte Secure Network Beacon */
int mesh_beacon_build(const uint8_t n[16], int flags, uint32_t iv, uint8_t out[22]);

/* a decoded network PDU */
struct mesh_net {
	int ctl, ttl;
	uint32_t seq;
	uint16_t src, dst;
	uint8_t transport[32];	/* lower transport PDU */
	size_t len;
	uint32_t iv;		/* IV index used */
};

/* decrypt an obfuscated network PDU (the AD payload of a Mesh Message); 0 = ok (NID and MIC matched) */
int mesh_net_decode(const struct mesh_netkeys *k, uint32_t iv_index, const uint8_t *pdu, size_t len,
		    struct mesh_net *out);
/* build one: n->transport/len/ctl/ttl/seq/src/dst, iv = IV index; returns the PDU length or -1 */
int mesh_net_encode(const struct mesh_netkeys *k, const struct mesh_net *n, uint8_t *pdu, size_t cap);

/* upper transport with an application key (AKF = 1): szmic 0 = 4-byte TransMIC */
int mesh_app_decrypt(const uint8_t appkey[16], int szmic, uint32_t seq, uint16_t src, uint16_t dst,
		     uint32_t iv, const uint8_t *in, size_t len, uint8_t *out);
int mesh_app_encrypt(const uint8_t appkey[16], int szmic, uint32_t seq, uint16_t src, uint16_t dst,
		     uint32_t iv, const uint8_t *in, size_t len, uint8_t *out);
