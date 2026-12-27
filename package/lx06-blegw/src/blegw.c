/* lx06-blegw: BLE gateway (the stock mibt_mesh_rtl role): Bluetooth Mesh devices of the Mi Home account,
 * bridged to the device cloud through lx06-miot (gw.c). The mesh node itself is mesh.c, the radio hci.c.
 *
 *   lx06-blegw            gateway daemon
 *   lx06-blegw -s         sniffer: decrypted mesh access messages, beacons and MiBeacons on stdout, with
 *                         the cached keys; -g addr [-p siid.piid] sends one Get to a unicast address
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gw.h"
#include "hci.h"
#include "mesh.h"

static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static const char *stamp(void)
{
	static char b[16];
	time_t t = time(NULL);
	strftime(b, sizeof b, "%H:%M:%S", localtime(&t));
	return b;
}

/* -g with -n: Get latency probe */
static int probe_addr = -1, probe_sent, probe_ok;
static long long probe_t, probe_sum;
static int probe_waiting;

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void sn_access(void *ctx, const struct mesh_rx *m)
{
	(void)ctx;
	if (probe_waiting && m->src == probe_addr && m->akf && (m->opcode == 0x8204 || m->opcode == 0xc58f03)) {
		long long dt = now_ms() - probe_t;
		probe_waiting = 0;
		probe_ok++;
		probe_sum += dt;
		printf("%s reply from %04x after %lld ms (rssi %d, ttl %d)\n", stamp(), m->src, dt, m->rssi, m->ttl);
		fflush(stdout);
		return;
	}
	printf("%s mesh %04x -> %04x seq %u ttl %d rssi %d ", stamp(), m->src, m->dst, m->seq, m->ttl, m->rssi);
	if (!m->akf) {
		printf("(device key, %zu bytes)\n", m->len);
	} else {
		printf("op %0*x params ", m->oplen * 2, m->opcode);
		for (size_t i = 0; i < m->len; i++) printf("%02x", m->params[i]);
		printf("\n");
	}
	fflush(stdout);
}

static void sn_beacon(void *ctx, int flags, uint32_t iv)
{
	(void)ctx;
	static uint32_t last = ~0u;
	if (iv == last) return;
	last = iv;
	printf("%s secure network beacon: flags %02x IV index %u%s\n", stamp(), flags, iv,
	       iv != mesh_iv() ? " (differs from the cloud's)" : "");
	fflush(stdout);
}

static void sn_other(void *ctx, const struct hci_adv *a)
{
	(void)ctx;
	for (size_t off = 0; off + 1 < a->len;) {
		size_t l = a->data[off];
		if (!l || off + 1 + l > a->len) break;
		const uint8_t *d = a->data + off + 2;
		if (a->data[off + 1] == 0x16 && l - 1 >= 7 && d[0] == 0x95 && d[1] == 0xfe) {
			unsigned fc = d[2] | d[3] << 8, pdid = d[4] | d[5] << 8, cnt = d[6];
			printf("%s mibeacon %02X:%02X:%02X:%02X:%02X:%02X pdid %u frame %u ctrl %04x%s rssi %d\n", stamp(),
			       a->addr[0], a->addr[1], a->addr[2], a->addr[3], a->addr[4], a->addr[5], pdid, cnt, fc,
			       fc & 0x08 ? " encrypted" : "", a->rssi);
			fflush(stdout);
		}
		off += 1 + l;
	}
}

static int sniff(const char *keys, int dev, int get_addr, int vsiid, int vpiid, int count)
{
	FILE *f = fopen(keys, "r");
	char *buf = malloc(1 << 16);
	size_t n = f && buf ? fread(buf, 1, (1 << 16) - 1, f) : 0;
	if (f) fclose(f);
	if (!buf) return 1;
	buf[n] = 0;
	cJSON *j = cJSON_Parse(buf);
	free(buf);
	int bad = mesh_set_keys(j);
	cJSON_Delete(j);
	if (bad) { fprintf(stderr, "blegw: no usable mesh keys in %s\n", keys); return 1; }
	struct mesh_cb cb = { .access = sn_access, .beacon = sn_beacon, .other_adv = sn_other };
	mesh_set_cb(&cb);
	struct hci *h = hci_open(dev);
	if (!h || hci_scan(h, 1, 60)) { fprintf(stderr, "blegw: cannot scan on hci%d\n", dev); hci_close(h); return 1; }
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "blegw: scanning\n");
	long long t_get = now_ms() + 2000;
	probe_addr = get_addr;
	while (!quit) {
		if (get_addr > 0 && now_ms() >= t_get) {
			static const uint8_t get[] = { 0x82, 0x01 };	/* Generic OnOff Get */
			uint8_t vget[] = { 0xc1, 0x8f, 0x03, (uint8_t)vsiid, (uint8_t)vpiid };	/* vendor property get */
			if (probe_sent == count) break;
			if (probe_waiting) printf("%s no reply\n", stamp());
			if (vsiid ? mesh_send((uint16_t)get_addr, vget, sizeof vget) : mesh_send((uint16_t)get_addr, get, sizeof get))
				fprintf(stderr, "blegw: send failed\n");
			probe_t = now_ms();
			probe_waiting = 1;
			probe_sent++;
			t_get = probe_t + 1500;
		}
		int to = mesh_tick(h);
		struct pollfd p = { .fd = hci_fd(h), .events = POLLIN };
		if (poll(&p, 1, to < 0 || to > 1000 ? 1000 : to) > 0 && hci_read(h, mesh_on_adv, NULL) < 0) break;
	}
	hci_advertise_stop(h);
	hci_close(h);
	if (probe_sent)
		printf("probe: adv %d ms / %d ms interval / kick %d: %d of %d answered, mean %lld ms\n", mesh_adv_ms,
		       mesh_adv_interval, mesh_adv_kick, probe_ok, probe_sent, probe_ok ? probe_sum / probe_ok : 0);
	fprintf(stderr, "blegw: mesh PDUs %u, NID match %u, decrypted %u, mesh beacons %u\n", mesh_n_pdu, mesh_n_nid,
		mesh_n_ok, mesh_n_beacon);
	return 0;
}

int main(int argc, char **argv)
{
	struct gw_opts o = {
		.bus = "/run/lx06/miot.sock",
		.keys = "/data/lx06/mesh_ctl.json",
		.devices = "/data/lx06/mesh_devices.json",
		.beacons = "/data/lx06/ble_devices.json",
	};
	int opt, use_syslog = 0, sn = 0, get_addr = -1, vsiid = 0, vpiid = 0, count = 1;
	while ((opt = getopt(argc, argv, "sk:D:b:d:g:p:n:w:i:K:Lh")) != -1) {
		if (opt == 's') sn = 1;
		else if (opt == 'L') use_syslog = 1;
		else if (opt == 'g') get_addr = (int)strtol(optarg, NULL, 16);
		else if (opt == 'p') sscanf(optarg, "%d.%d", &vsiid, &vpiid);
		else if (opt == 'n') count = atoi(optarg);
		else if (opt == 'w') mesh_adv_ms = atoi(optarg);
		else if (opt == 'i') mesh_adv_interval = atoi(optarg);
		else if (opt == 'K') mesh_adv_kick = atoi(optarg);
		else if (opt == 'k') o.keys = optarg;
		else if (opt == 'D') o.devices = optarg;
		else if (opt == 'b') o.bus = optarg;
		else if (opt == 'd') o.hci = atoi(optarg);
		else {
			fprintf(stderr, "usage: lx06-blegw [-s [-g addr [-p siid.piid]]] [-k keys.json] [-D devices.json]\n"
					"                  [-b miot.sock] [-d hci] [-L]\n"
					"  -s  sniff mesh and MiBeacon traffic (no gateway)\n"
					"  -g  with -s: send Generic OnOff Get to a unicast address (hex) after 2 s\n"
					"  -p  with -g: send the Xiaomi vendor property get (C1) for siid.piid instead\n"
					"  -n  with -g: send that many Gets, 1.5 s apart, and time the replies\n"
					"  -w/-i  advertising window / interval per message, ms (150 / 20)\n"
					"  -K  restart advertising every that many ms within the window (20, 0: off)\n"
					"  -L  log to syslog\n");
			return opt == 'h' ? 0 : 2;
		}
	}
	if (use_syslog) {
		FILE *lg = popen("exec logger -t lx06-blegw", "w");
		if (lg) dup2(fileno(lg), 2);
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	return sn ? sniff(o.keys, o.hci, get_addr, vsiid, vpiid, count) : gw_run(&o);
}
