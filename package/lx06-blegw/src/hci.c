/* HCI over a raw Bluetooth socket (HCI_CHANNEL_RAW, as the stock mibt_mesh_rtl did next to bluetoothd).
 * Commands are synchronous (wait for Command Complete/Status, 2 s); advertising reports arrive as LE Meta
 * events and are handed out by hci_read(). The kernel keeps owning the device (no user channel), so other
 * users (BlueZ, A2DP) can be added later. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "hci.h"

/* <bluetooth/hci.h> is not part of the musl toolchain */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI 0
#define HCI_FILTER 2
#define HCI_CHANNEL_RAW 0
#define HCIDEVUP _IOW('H', 201, int)
#define EVT_CMD_COMPLETE 0x0e
#define EVT_CMD_STATUS 0x0f
#define EVT_LE_META 0x3e
#define LE_ADV_REPORT 0x02

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

struct hci {
	int fd;
	int scanning, scan_ms;
	void (*cb)(void *ctx, const struct hci_adv *a);
	void *ctx;
};

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

struct hci *hci_open(int dev)
{
	struct hci *h = calloc(1, sizeof *h);
	if (!h) return NULL;
	h->fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (h->fd < 0) { free(h); return NULL; }
	if (ioctl(h->fd, HCIDEVUP, dev) < 0 && errno != EALREADY) {
		fprintf(stderr, "blegw: hci%d up: %s\n", dev, strerror(errno));
		close(h->fd);
		free(h);
		return NULL;
	}
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = (unsigned short)dev, .hci_channel = HCI_CHANNEL_RAW };
	struct hci_filter f = { .type_mask = 1u << 4 /* event packets */ };
	f.event_mask[0] = 1u << EVT_CMD_COMPLETE | 1u << EVT_CMD_STATUS;
	f.event_mask[1] = 1u << (EVT_LE_META - 32);
	if (bind(h->fd, (struct sockaddr *)&a, sizeof a) || setsockopt(h->fd, SOL_HCI, HCI_FILTER, &f, sizeof f)) {
		fprintf(stderr, "blegw: hci%d: %s\n", dev, strerror(errno));
		close(h->fd);
		free(h);
		return NULL;
	}
	return h;
}

void hci_close(struct hci *h)
{
	if (!h) return;
	if (h->scanning) hci_scan(h, 0, 0);
	close(h->fd);
	free(h);
}

int hci_fd(const struct hci *h) { return h->fd; }

static void parse_le_meta(struct hci *h, const uint8_t *p, size_t n)
{
	if (n < 2 || p[0] != LE_ADV_REPORT || !h->cb) return;
	int num = p[1];
	size_t off = 2;
	for (int i = 0; i < num; i++) {	/* one report per event in practice; reports are laid out in sequence */
		if (off + 9 > n) return;
		struct hci_adv a;
		a.evt_type = p[off];
		a.addr_type = p[off + 1];
		for (int k = 0; k < 6; k++) a.addr[k] = p[off + 2 + 5 - k];
		size_t dl = p[off + 8];
		if (off + 9 + dl + 1 > n) return;
		a.data = p + off + 9;
		a.len = dl;
		a.rssi = (int8_t)p[off + 9 + dl];
		h->cb(h->ctx, &a);
		off += 9 + dl + 1;
	}
}

/* handle one event packet; returns the opcode it completes (0 if none) and its status */
static unsigned handle_event(struct hci *h, const uint8_t *b, size_t n, int *status)
{
	if (n < 3 || b[0] != 0x04) return 0;
	size_t plen = b[2];
	const uint8_t *p = b + 3;
	if (3 + plen > n) return 0;
	if (b[1] == EVT_CMD_COMPLETE && plen >= 4) { *status = p[3]; return (unsigned)(p[1] | p[2] << 8); }
	if (b[1] == EVT_CMD_STATUS && plen >= 4) { *status = p[0]; return (unsigned)(p[2] | p[3] << 8); }
	if (b[1] == EVT_LE_META) parse_le_meta(h, p, plen);
	return 0;
}

static int cmd(struct hci *h, unsigned opcode, const void *param, size_t len)
{
	uint8_t b[4 + 255];
	b[0] = 0x01;
	b[1] = (uint8_t)opcode;
	b[2] = (uint8_t)(opcode >> 8);
	b[3] = (uint8_t)len;
	memcpy(b + 4, param, len);
	if (write(h->fd, b, 4 + len) != (ssize_t)(4 + len)) return -1;
	long long deadline = now_ms() + 2000;
	for (;;) {
		long long left = deadline - now_ms();
		struct pollfd p = { .fd = h->fd, .events = POLLIN };
		if (left <= 0 || poll(&p, 1, (int)left) <= 0) {
			fprintf(stderr, "blegw: HCI command 0x%04x timed out\n", opcode);
			return -1;
		}
		uint8_t e[260];
		ssize_t r = read(h->fd, e, sizeof e);
		if (r <= 0) return -1;
		int status = 0;
		if (handle_event(h, e, (size_t)r, &status) == opcode) {
			if (status) fprintf(stderr, "blegw: HCI command 0x%04x: status 0x%02x\n", opcode, status);
			return status ? -1 : 0;
		}
	}
}

int hci_scan(struct hci *h, int enable, int interval_ms)
{
	if (enable) {
		/* 3/4 duty: a continuous LE scan starves classic inquiry/page scan on the shared radio (the phone
		 * neither finds nor connects to the Bluetooth speaker); mesh repeats every PDU, so a 25% gap costs
		 * little */
		unsigned iv = (unsigned)(interval_ms * 1000 / 625), win = iv * 3 / 4;
		uint8_t sp[7] = { 0x00 /* passive */, (uint8_t)iv, (uint8_t)(iv >> 8), (uint8_t)win, (uint8_t)(win >> 8),
				  0x00, 0x00 };
		uint8_t off[2] = { 0, 0 };
		cmd(h, 0x200c, off, 2);	/* parameters can only change while disabled */
		if (cmd(h, 0x200b, sp, sizeof sp)) return -1;
		h->scan_ms = interval_ms;
	}
	uint8_t en[2] = { (uint8_t)(enable != 0), 0x00 /* report duplicates: mesh needs every packet */ };
	if (cmd(h, 0x200c, en, 2)) return -1;
	h->scanning = enable;
	return 0;
}

static int advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms, const uint8_t *rsp, size_t rsp_len)
{
	if (len > 31 || rsp_len > 31) return -1;
	unsigned iv = (unsigned)(interval_ms * 1000 / 625);
	if (iv < 0x20) iv = 0x20;
	uint8_t ap[15] = { (uint8_t)iv, (uint8_t)(iv >> 8), (uint8_t)iv, (uint8_t)(iv >> 8),
			   rsp ? 0x00 : 0x03 /* ADV_IND or ADV_NONCONN_IND */, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00 };
	uint8_t data[32] = { (uint8_t)len };
	memcpy(data + 1, ad, len);
	uint8_t off = 0, on = 1;
	cmd(h, 0x200a, &off, 1);
	if (cmd(h, 0x2006, ap, sizeof ap) || cmd(h, 0x2008, data, sizeof data)) return -1;
	if (rsp) {
		uint8_t scan[32] = { (uint8_t)rsp_len };
		memcpy(scan + 1, rsp, rsp_len);
		if (cmd(h, 0x2009, scan, sizeof scan)) return -1;
	}
	return cmd(h, 0x200a, &on, 1);
}

int hci_advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms)
{
	return advertise(h, ad, len, interval_ms, NULL, 0);
}

int hci_peripheral(struct hci *h, const uint8_t *ad, size_t len, const uint8_t *rsp, size_t rsp_len)
{
	return advertise(h, ad, len, 100, rsp, rsp_len);
}

int hci_advertise_kick(struct hci *h)
{
	uint8_t off = 0, on = 1;
	cmd(h, 0x200a, &off, 1);
	return cmd(h, 0x200a, &on, 1);
}

int hci_advertise_stop(struct hci *h)
{
	uint8_t off = 0;
	return cmd(h, 0x200a, &off, 1);
}

int hci_read(struct hci *h, void (*cb)(void *ctx, const struct hci_adv *a), void *ctx)
{
	h->cb = cb;
	h->ctx = ctx;
	for (;;) {
		uint8_t e[260];
		ssize_t r = recv(h->fd, e, sizeof e, MSG_DONTWAIT);
		if (r < 0) return errno == EAGAIN || errno == EINTR ? 0 : -1;
		if (r == 0) return -1;
		int status;
		handle_event(h, e, (size_t)r, &status);
	}
}

/* mgmt Set Low Energy on hciN. Without bluetoothd nobody sets the kernel's HCI_LE_ENABLED on a dual-mode
 * controller, and its LE connect (L2CAP) then fails at once with ECONNREFUSED; our raw-socket scan and
 * advertising never needed it. Idempotent; 0 or -1. */
int hci_kernel_le(int dev)
{
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0) return -1;
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = 0xffff, .hci_channel = 3 /* control */ };
	uint8_t q[7] = { 0x0d, 0x00, (uint8_t)dev, (uint8_t)(dev >> 8), 1, 0, 1 };	/* Set Low Energy, on */
	int rc = -1;
	if (bind(fd, (struct sockaddr *)&a, sizeof a) || write(fd, q, sizeof q) != (ssize_t)sizeof q) goto out;
	long long until = now_ms() + 2000;
	while (now_ms() < until) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, 200) <= 0) continue;
		uint8_t r[64];
		ssize_t n = read(fd, r, sizeof r);
		/* Command Complete (1) / Command Status (2) for opcode 0x000d: [event][index][len][opcode][status] */
		if (n >= 9 && (r[0] == 1 || r[0] == 2) && r[1] == 0 && r[6] == 0x0d && r[7] == 0) {
			rc = r[8] ? -1 : 0;
			if (rc) fprintf(stderr, "blegw: mgmt Set LE: status %u\n", r[8]);
			break;
		}
	}
out:
	close(fd);
	return rc;
}
