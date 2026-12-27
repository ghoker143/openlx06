/* Adding a new Mijia BLE Mesh device ("prov_mesh_secure" of the stock mibt_mesh_rtl): not PB-ADV but a GATT
 * session on the Mi service FE95, a certificate exchange vouched for by the cloud, and provisioning data
 * encrypted with a cloud-issued static OOB.
 *
 *  1. GATT: find service FE95, its characteristics (version 0x0004, control point 0x0010, secure auth 0x0016)
 *     and their CCCDs; read the version; enable notifications on 0x0016, then on 0x0010.
 *  2. Control point (write without response, 4 bytes LE): 0x40 "start registration".
 *  3. RDT (rdt.h) over 0x0016: receive the device certificate, then dev_info(12) | manu_cert_id(8) | key(64).
 *  4. _sync.ble_mesh_device_auth {pdid, dev_mesh_pub (b64 key), dev_cert (b64), manu_cert_id (hex, the 8 bytes
 *     reversed), dev_info (hex), oob 0, code ""} -> {sign, pub, server_cert (b64), did}.
 *  5. RDT send: type 7 server_cert, type 3 cloud pub, type 8 cloud sign; then receive the device sign (64).
 *  6. _sync.ble_mesh_device_bind {auth_only false, did, token "", mac "AA:..", pdid, sign (b64 device sign)}
 *     -> {static_oob (hex), address, appkey {key, id, bind_id}, elements [{num, model_id ["hex", ..]}]}.
 *  7. Device key: R random, H = SHA-256(R | static_oob), devkey[i] = H[i] ^ H[31 - i].
 *     Control point 0x43, then RDT type 9 with AES-CCM(key = static_oob, nonce = static_oob[0..7], 4-byte MIC) of
 *       01 10 devkey | 02 19 netkey idx(LE16) flags iv(LE32) unicast(LE16) | 03 14 idx(LE16) appidx(LE16) appkey |
 *       04 len {element(LE16) company(LE16) model(LE16) appidx(LE16)}...
 *  8. Control point notification 0x41 success / 0x42 failure; disconnect.
 *  9. _sync.ble_mesh_provision_done {result 0|1, did, from 0, device_key hex, auth hex(SHA-256(static_oob)[0..15])},
 *     then _sync.ble_mesh_dev_info {did, fw_ver, mcu_ver, hw_ver, sn, latitude, longitude, internetip}.
 * Cloud steps are tried up to 3 times when unanswered. */
#pragma once
#include <cjson/cJSON.h>
#include <stddef.h>
#include <stdint.h>
#include "rdt.h"

struct prov_net {
	uint8_t key[16];
	uint16_t idx;
	uint8_t flags;
	uint32_t iv;
};

struct prov_ops {
	void *ctx;
	/* send one ATT PDU; 0 or -1 */
	int (*att)(void *ctx, const uint8_t *pdu, size_t len);
	/* a cloud request (params taken over); answer later with prov_cloud() */
	void (*cloud)(void *ctx, const char *method, cJSON *params);
	/* the GATT part is over: disconnect */
	void (*close)(void *ctx);
};

enum {
	P_CONNECT, P_SERVICE, P_CHARS, P_VERSION, P_CCCD_AUTH, P_CCCD_CTRL,
	P_DEV_CERT, P_DEV_PUB, P_AUTH, P_SEND_CERT, P_SEND_PUB, P_SEND_SIGN, P_DEV_SIGN, P_BIND,
	P_SEND_DATA, P_RESULT, P_DONE, P_INFO, P_FINISHED
};

struct prov {
	struct prov_ops ops;
	struct prov_net net;
	uint8_t mac[6];		/* most significant byte first */
	unsigned pid;
	int state, tries, ok, provisioned;
	int ok_result;		/* provision_done "result": 0 success, 1 failure */
	const char *error;	/* why it failed (static) */
	long long deadline, until;
	uint16_t svc_start, svc_end, find_next;
	uint16_t h_ver, h_ctrl, h_ctrl_cccd, h_auth, h_auth_cccd;
	uint16_t last_char;	/* value handle of the characteristic the next 0x2902 belongs to */
	int pending_req;	/* ATT request opcode awaiting its response (0 none) */
	char fw_ver[24];
	char did[40];
	struct rdt rdt;
	uint8_t cert[800];
	size_t cert_len;
	uint8_t devinfo[128];	/* dev_info | manu_cert_id | public key */
	size_t devinfo_len;
	uint8_t cloud_sign[64], cloud_pub[64], dev_sign[64], server_cert[800];
	size_t server_cert_len;
	uint8_t static_oob[16], devkey[16], appkey[16];
	uint16_t unicast;
	uint8_t models[248];
	size_t models_len;
};

void prov_start(struct prov *p, const struct prov_ops *ops, const uint8_t mac[6], unsigned pid,
		const struct prov_net *net, long long now);
/* the LE link is up */
void prov_connected(struct prov *p, long long now);
void prov_att(struct prov *p, const uint8_t *pdu, size_t len, long long now);
/* the answer to ops.cloud: result or error, both NULL when it timed out */
void prov_cloud(struct prov *p, const cJSON *result, const cJSON *error, long long now);
void prov_disconnected(struct prov *p, long long now);
/* ms until prov_tick is due again; -1 once finished (p->ok, p->error, p->did) */
int prov_tick(struct prov *p, long long now);
/* the encrypted provisioning data (exposed for tests); length or -1 */
int prov_compose(const struct prov *p, uint8_t *out, size_t cap);
