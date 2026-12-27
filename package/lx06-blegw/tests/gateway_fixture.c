/* Real gateway state machine with a fake BLE radio and one lamp. A file named
 * by GW_HOLD delays write acknowledgements for cancellation tests. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../src/gw.c"

static struct dev *lamp;
static unsigned char last;
static struct { uint16_t dst; unsigned char value; } replies[64];
static int reply_count;

int mesh_send(uint16_t dst, const uint8_t *msg, size_t len)
{
	if (dst != lamp->addr || len < 2) return -1;
	if (msg[0] == 0xc3) last = msg[5];
	fprintf(stderr, "fixture mesh %04x %02x %u\n", dst, msg[0], last);
	const char *hold = getenv("GW_HOLD");
	if ((msg[0] != 0xc3 || !hold || access(hold, F_OK)) && reply_count < 64)
		replies[reply_count++] = (typeof(replies[0])){ dst, last };
	return 0;
}

int mesh_send_keys(uint16_t dst, const uint8_t *msg, size_t len, uint64_t net_id, uint64_t app_id)
{
	(void)net_id; (void)app_id;
	return mesh_send(dst, msg, len);
}
int mesh_have_keys(void) { return 1; }
int mesh_prov_net(uint8_t key[16], uint16_t *idx, uint8_t *flags, uint32_t *iv)
{
	memset(key, 1, 16); *idx = 0; *flags = 0; *iv = 0;
	return 0;
}
void mesh_key_counts(int *nets, int *apps) { *nets = *apps = 1; }
uint32_t mesh_iv(void) { return 0; }
uint16_t mesh_own_addr(void) { return 8; }
int mesh_iv_update(void) { return 0; }
int mesh_key_refresh(void) { return 0; }
int mesh_set_keys(const cJSON *j) { (void)j; return 0; }
void mesh_set_cb(const struct mesh_cb *cb) { (void)cb; }
void mesh_on_adv(void *ctx, const struct hci_adv *a) { (void)ctx; (void)a; }
int mesh_tick(struct hci *h) { (void)h; return -1; }
int mesh_idle(void) { return 1; }
int mesh_pb_tick(struct pb_link *l, long long now) { (void)l; (void)now; return -1; }
void beacon_init(const char *cache) { (void)cache; }
void beacon_on_adv(void *ctx, const struct hci_adv *a) { (void)ctx; (void)a; }
void beacon_tick(void) {}
void beacon_device_list(cJSON *arr) { (void)arr; }
void beacon_catalog(cJSON *arr) { (void)arr; }
cJSON *beacon_property(const char *did, int siid, int piid) { (void)did; (void)siid; (void)piid; return NULL; }
struct hci *hci_open(int dev) { (void)dev; return (struct hci *)1; }
void hci_close(struct hci *h) { (void)h; }
int hci_fd(const struct hci *h) { (void)h; return -1; }
int hci_scan(struct hci *h, int enable, int interval_ms)
{ (void)h; (void)enable; (void)interval_ms; return 0; }
int hci_advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms)
{ (void)h; (void)ad; (void)len; (void)interval_ms; return 0; }
int hci_advertise_kick(struct hci *h) { (void)h; return 0; }
int hci_advertise_stop(struct hci *h) { (void)h; return 0; }
int hci_read(struct hci *h, void (*cb)(void *, const struct hci_adv *), void *ctx)
{ (void)h; (void)cb; (void)ctx; return -1; }
int hci_kernel_le(int dev) { (void)dev; return 0; }

int main(void)
{
	static const struct gw_opts opts = {
		.hci = 0, .bus = "/run/lx06/miot.sock", .keys = "/run/gw-keys.json",
		.devices = "/run/gw-devices.json", .beacons = "/run/gw-beacons.json",
	};
	G.o = &opts;
	G.h = (struct hci *)1;
	G.bus = G.bind.fd = -1;
	G.enabled = 1;
	G.next_id = 1;
	G.ndev = 1;
	lamp = &G.dev[0];
	lamp->addr = 0x100;
	lamp->ele = lamp->heard = 1;
	lamp->state = L_OK;
	lamp->pdid = 42;
	lamp->seen = time(NULL);
	strcpy(lamp->did, "lamp");
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .op = 0xc5 };
	p->n = 1;
	bus_connect();
	for (;;) {
		if (G.bus >= 0) bus_read();
		else {
			G.bus_retry = 0;
			bus_connect();
		}
		advance_all();
		tx_due();
		for (int i = 0; i < reply_count; i++) {
			uint8_t raw[4] = { replies[i].value };
			status_bytes(lamp, replies[i].dst, 2, 1, raw, 1, 1);
		}
		reply_count = 0;
		usleep(1000);
	}
}
