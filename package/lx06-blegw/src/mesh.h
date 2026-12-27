/* Bluetooth Mesh node on the advertising bearer for lx06-blegw: network keys from the cloud, receive pipeline
 * (network / lower transport with segment reassembly / upper transport with the application key) and a send
 * queue of unsegmented and SAR-segmented access messages from the gateway's unicast address, including Segment Ack. */
#pragma once
#include <cjson/cJSON.h>
#include <stddef.h>
#include <stdint.h>

struct hci;
struct hci_adv;

#define MESH_OWN_ADDR 0x0003	/* bootstrap only, before ctl_info supplies uni_address */
#define MESH_GROUP 0xfeff	/* where the devices publish their status (cloud: ctl_group_address) */
#define MESH_KEY_DEFAULT UINT64_MAX	/* netkey/appkey id: use primary_netkey + ctl_appkey */

struct mesh_rx {
	uint16_t src, dst;
	uint32_t seq;
	int ttl, rssi;
	int akf;		/* 0: device key (not decrypted) */
	uint32_t opcode;	/* 1, 2 or 3 bytes, as sent (vendor: 0xC58F03 for C5 + company 0x038F) */
	int oplen;
	const uint8_t *params;
	size_t len;
};

struct mesh_cb {
	void *ctx;
	void (*access)(void *ctx, const struct mesh_rx *m);
	void (*beacon)(void *ctx, int flags, uint32_t iv);	/* authenticated secure network beacon */
	void (*other_adv)(void *ctx, const struct hci_adv *a);	/* not mesh: MiBeacons and the like */
};

/* the result object of _sync.ble_mesh_ctl_info (or {"result":..} around it); 0 or -1 */
int mesh_set_keys(const cJSON *ctl_info);
uint16_t mesh_own_addr(void);
int mesh_have_keys(void);
/* primary NetKey, its index, flags and IV Index for provisioning a node; 0 or -1 (no keys) */
int mesh_prov_net(uint8_t key[16], uint16_t *idx, uint8_t *flags, uint32_t *iv);
void mesh_key_counts(int *nets, int *apps);
uint32_t mesh_iv(void);
int mesh_iv_update(void);
/* Secure Network Beacon Key Refresh Flag (1 only in Key Refresh Phase 2) */
int mesh_key_refresh(void);
/* Key Refresh phase of the primary NetKey: 0 normal, 1 distributing new keys, 2 using new keys */
int mesh_key_refresh_phase(void);
/* phase for a NetKey id; -1 if unknown */
int mesh_key_refresh_phase_get(uint64_t net_id);
/* Config Key Refresh Phase Set transitions 2/3 (1.0.1 Table 4.31); 0 or -1 */
int mesh_key_refresh_phase_set(uint64_t net_id, int transition);
void mesh_iv_state(int *update, int *refresh);
void mesh_set_cb(const struct mesh_cb *cb);
/* feed an advertising report */
void mesh_on_adv(void *ctx, const struct hci_adv *a);
/* queue an access message (opcode + parameters, up to 380 bytes) to dst; long messages use SAR and BlockAck */
int mesh_send(uint16_t dst, const uint8_t *msg, size_t len);
/* same, selecting a net/app key pair by cloud ids (MESH_KEY_DEFAULT for the ctl pair) */
int mesh_send_keys(uint16_t dst, const uint8_t *msg, size_t len, uint64_t net_id, uint64_t app_id);
/* Nothing waits to be aired. Whoever has several messages sends the next one only now: a message gets its sequence
 * number when it is queued and cannot overtake or be taken back any more. */
int mesh_idle(void);
/* drive the send queue: returns ms until it needs to run again (-1 idle) */
int mesh_tick(struct hci *h);
struct pb_link;
int mesh_pb_tick(struct pb_link *link, long long now);
/* advertising window per message and interval (ms) */
extern int mesh_adv_ms, mesh_adv_interval;
/* restart advertising this often within the window (ms, 0 off): see hci_advertise_kick */
extern int mesh_adv_kick;
/* counters for the sniffer */
extern unsigned mesh_n_pdu, mesh_n_nid, mesh_n_ok, mesh_n_beacon;
