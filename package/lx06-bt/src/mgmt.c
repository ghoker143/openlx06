/* Minimal client of Linux's Bluetooth management socket. No BlueZ or D-Bus is involved: the kernel
 * does the link layer, SSP pairing and L2CAP; this sets classic settings, answers pairing requests and
 * restores link keys. Raw HCI used by lx06-blegw is left alone. */
#define _GNU_SOURCE
#include "mgmt.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#define HCI_CHANNEL_CONTROL 3
#define HCI_DEV_NONE 0xffff

#define MGMT_OP_READ_INFO 0x0004
#define MGMT_OP_SET_DISCOVERABLE 0x0006
#define MGMT_OP_SET_CONNECTABLE 0x0007
#define MGMT_OP_SET_FAST_CONNECTABLE 0x0008
#define MGMT_OP_SET_BONDABLE 0x0009
#define MGMT_OP_SET_SSP 0x000b
#define MGMT_OP_SET_DEV_CLASS 0x000e
#define MGMT_OP_SET_LOCAL_NAME 0x000f
#define MGMT_OP_ADD_UUID 0x0010
#define MGMT_OP_LOAD_LINK_KEYS 0x0012
#define MGMT_OP_DISCONNECT 0x0014
#define MGMT_OP_PIN_CODE_NEG_REPLY 0x0017
#define MGMT_OP_SET_IO_CAPABILITY 0x0018
#define MGMT_OP_UNPAIR_DEVICE 0x001b
#define MGMT_OP_USER_CONFIRM_REPLY 0x001c
#define MGMT_OP_USER_CONFIRM_NEG_REPLY 0x001d
#define MGMT_OP_SET_SECURE_CONN 0x002d

#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002
#define MGMT_EV_NEW_SETTINGS 0x0006

#define MAX_KEYS 16

struct sockaddr_hci {
	uint16_t family;
	uint16_t dev;
	uint16_t channel;
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int mgmt_open(struct mgmt *m)
{
	void (*cb)(void *, uint16_t, const uint8_t *, size_t) = m->on_event;
	void *ctx = m->ctx;
	memset(m, 0, sizeof *m);
	m->on_event = cb;
	m->ctx = ctx;
	m->fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	m->index = 0;
	if (m->fd < 0) return -1;
	struct sockaddr_hci a = { .family = AF_BLUETOOTH, .dev = HCI_DEV_NONE, .channel = HCI_CHANNEL_CONTROL };
	if (bind(m->fd, (struct sockaddr *)&a, sizeof a)) {
		mgmt_close(m);
		return -1;
	}
	int fl = fcntl(m->fd, F_GETFL);
	if (fl < 0 || fcntl(m->fd, F_SETFL, fl | O_NONBLOCK)) {
		mgmt_close(m);
		return -1;
	}
	return 0;
}

void mgmt_close(struct mgmt *m)
{
	if (!m || m->fd < 0) return;
	close(m->fd);
	m->fd = -1;
	m->qn = 0;
}

static int settings_reply(uint16_t op)
{
	return op == MGMT_OP_SET_CONNECTABLE || op == MGMT_OP_SET_DISCOVERABLE || op == MGMT_OP_SET_BONDABLE ||
	       op == MGMT_OP_SET_FAST_CONNECTABLE ||
	       op == MGMT_OP_SET_SSP || op == MGMT_OP_SET_SECURE_CONN;
}

static void enqueue(struct mgmt *m, uint16_t ev, const uint8_t *p, size_t n)
{
	if (m->qn >= MGMT_QUEUE || n > sizeof m->q[0]) {
		fprintf(stderr, "bt: management event 0x%04x dropped\n", ev);
		return;
	}
	m->qev[m->qn] = ev;
	m->qlen[m->qn] = n;
	memcpy(m->q[m->qn], p, n);
	m->qn++;
}

/* Returns 0 for any other event (settings cached, the rest queued when queue_others, else delivered),
 * 1 for a successful completion/status of want_op, or 1 + mgmt status for a failure. */
static int event(struct mgmt *m, const uint8_t *b, size_t n, uint16_t want_op, int queue_others)
{
	if (n < 6) return 0;
	uint16_t ev = le16(b), idx = le16(b + 2), len = le16(b + 4);
	if (len > n - 6) return 0;
	if (ev == MGMT_EV_NEW_SETTINGS && len >= 4) {
		m->current = le32(b + 6);
		return 0;
	}
	if (ev == MGMT_EV_CMD_COMPLETE && len >= 3) {
		uint16_t op = le16(b + 6);
		if (!want_op || op != want_op) return 0;
		uint8_t status = b[8];
		if (!status) {
			if (idx != HCI_DEV_NONE) m->index = idx;
			size_t dl = (size_t)len - 3;
			if (op == MGMT_OP_READ_INFO && dl >= 280) {
				/* struct mgmt_rp_read_info: bdaddr 6, version 1, manufacturer 2, supported 4,
				 * current 4, dev_class 3, name 249, short_name 11 */
				memcpy(m->addr, b + 9, 6);
				m->supported = le32(b + 9 + 9);
				m->current = le32(b + 9 + 13);
			} else if (settings_reply(op) && dl >= 4)
				m->current = le32(b + 9);
		}
		return 1 + status;
	}
	if (ev == MGMT_EV_CMD_STATUS && len >= 3) {
		uint16_t op = le16(b + 6);
		if (!want_op || op != want_op) return 0;
		return 1 + b[8];
	}
	if (ev == MGMT_EV_CMD_COMPLETE || ev == MGMT_EV_CMD_STATUS) return 0;
	if (queue_others) enqueue(m, ev, b + 6, len);
	else if (m->on_event) m->on_event(m->ctx, ev, b + 6, len);
	return 0;
}

static int command(struct mgmt *m, uint16_t op, const uint8_t *payload, size_t plen)
{
	if (m->fd < 0 || plen > 600) return -1;
	if (m->index < 0) return -1;
	uint8_t cmd[6 + 600];
	put16(cmd, op);
	put16(cmd + 2, (uint16_t)m->index);
	put16(cmd + 4, (uint16_t)plen);
	if (plen) memcpy(cmd + 6, payload, plen);
	if (send(m->fd, cmd, 6 + plen, MSG_NOSIGNAL) != (ssize_t)(6 + plen)) return -1;

	long long deadline = now_ms() + 2000;
	uint8_t buf[1024];
	for (;;) {
		long long left = deadline - now_ms();
		if (left <= 0) return -1;
		struct pollfd p = { .fd = m->fd, .events = POLLIN };
		int r = poll(&p, 1, (int)left);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		ssize_t n = recv(m->fd, buf, sizeof buf, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
			return -1;
		}
		if (!n) return -1;
		int res = event(m, buf, (size_t)n, op, 1);
		if (res) return res - 1;	/* 0 or positive mgmt status */
	}
}

int mgmt_read_info(struct mgmt *m)
{
	if (m->index < 0) m->index = 0;
	return command(m, MGMT_OP_READ_INFO, NULL, 0);
}

static int set1(struct mgmt *m, uint16_t op, uint8_t v) { return command(m, op, &v, 1); }

int mgmt_set_connectable(struct mgmt *m, int on) { return set1(m, MGMT_OP_SET_CONNECTABLE, on ? 1 : 0); }
int mgmt_set_fast_connectable(struct mgmt *m, int on) { return set1(m, MGMT_OP_SET_FAST_CONNECTABLE, on ? 1 : 0); }
int mgmt_set_bondable(struct mgmt *m, int on) { return set1(m, MGMT_OP_SET_BONDABLE, on ? 1 : 0); }
int mgmt_set_ssp(struct mgmt *m, int on) { return set1(m, MGMT_OP_SET_SSP, on ? 1 : 0); }
int mgmt_set_secure_conn(struct mgmt *m, int on) { return set1(m, MGMT_OP_SET_SECURE_CONN, on ? 1 : 0); }
int mgmt_set_io_capability(struct mgmt *m, uint8_t cap) { return set1(m, MGMT_OP_SET_IO_CAPABILITY, cap); }

int mgmt_set_discoverable(struct mgmt *m, int on)
{
	uint8_t v[3] = { on ? 1 : 0, 0, 0 };	/* val, timeout le16 (0 = indefinite/general) */
	return command(m, MGMT_OP_SET_DISCOVERABLE, v, sizeof v);
}

int mgmt_set_dev_class(struct mgmt *m, uint8_t major, uint8_t minor)
{
	uint8_t v[2] = { major, minor };
	return command(m, MGMT_OP_SET_DEV_CLASS, v, sizeof v);
}

int mgmt_set_local_name(struct mgmt *m, const char *name)
{
	uint8_t v[249 + 11] = { 0 };
	size_t n = strlen(name);
	if (n > 248) n = 248;
	/* do not cut a UTF-8 sequence */
	while (n && ((uint8_t)name[n] & 0xc0) == 0x80) n--;
	memcpy(v, name, n);
	return command(m, MGMT_OP_SET_LOCAL_NAME, v, sizeof v);
}

int mgmt_add_uuid16(struct mgmt *m, uint16_t uuid, uint8_t svc_hint)
{
	/* 128-bit UUID, little-endian: 0000xxxx-0000-1000-8000-00805f9b34fb */
	static const uint8_t base[16] = { 0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
					  0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint8_t v[17];
	memcpy(v, base, 16);
	put16(v + 12, uuid);
	v[16] = svc_hint;
	return command(m, MGMT_OP_ADD_UUID, v, sizeof v);
}

int mgmt_load_link_keys(struct mgmt *m, const struct mgmt_link_key *k, int n)
{
	if (n < 0 || n > MAX_KEYS) return -1;
	uint8_t v[3 + MAX_KEYS * 25];
	v[0] = 0;	/* no debug keys */
	put16(v + 1, (uint16_t)n);
	for (int i = 0; i < n; i++) {
		uint8_t *e = v + 3 + i * 25;
		memcpy(e, k[i].addr, 6);
		e[6] = k[i].type;
		e[7] = k[i].key_type;
		memcpy(e + 8, k[i].val, 16);
		e[24] = k[i].pin_len;
	}
	return command(m, MGMT_OP_LOAD_LINK_KEYS, v, 3 + (size_t)n * 25);
}

static int addr_cmd(struct mgmt *m, uint16_t op, const uint8_t addr[6], uint8_t type, int extra, uint8_t x)
{
	uint8_t v[8];
	memcpy(v, addr, 6);
	v[6] = type;
	v[7] = x;
	return command(m, op, v, extra ? 8 : 7);
}

int mgmt_user_confirm(struct mgmt *m, const uint8_t addr[6], uint8_t type, int accept)
{
	return addr_cmd(m, accept ? MGMT_OP_USER_CONFIRM_REPLY : MGMT_OP_USER_CONFIRM_NEG_REPLY, addr, type, 0, 0);
}

int mgmt_pin_code_neg(struct mgmt *m, const uint8_t addr[6], uint8_t type)
{
	return addr_cmd(m, MGMT_OP_PIN_CODE_NEG_REPLY, addr, type, 0, 0);
}

int mgmt_disconnect(struct mgmt *m, const uint8_t addr[6], uint8_t type)
{
	return addr_cmd(m, MGMT_OP_DISCONNECT, addr, type, 0, 0);
}

int mgmt_unpair(struct mgmt *m, const uint8_t addr[6], uint8_t type)
{
	return addr_cmd(m, MGMT_OP_UNPAIR_DEVICE, addr, type, 1, 1);	/* and disconnect */
}

int mgmt_pollfd(const struct mgmt *m, struct pollfd *p)
{
	if (!m || m->fd < 0) return 0;
	*p = (struct pollfd){ .fd = m->fd, .events = POLLIN };
	return 1;
}

int mgmt_pending(const struct mgmt *m) { return m && m->fd >= 0 && m->qn > 0; }

void mgmt_handle(struct mgmt *m)
{
	if (!m || m->fd < 0) return;
	/* queued first, in order; a handler may run commands that queue more */
	while (m->qn > 0) {
		uint8_t p[sizeof m->q[0]];
		uint16_t ev = m->qev[0];
		size_t n = m->qlen[0];
		memcpy(p, m->q[0], n);
		m->qn--;
		memmove(m->qev, m->qev + 1, (size_t)m->qn * sizeof m->qev[0]);
		memmove(m->qlen, m->qlen + 1, (size_t)m->qn * sizeof m->qlen[0]);
		memmove(m->q, m->q + 1, (size_t)m->qn * sizeof m->q[0]);
		if (m->on_event) m->on_event(m->ctx, ev, p, n);
		if (m->fd < 0) return;
	}
	uint8_t buf[1024];
	for (;;) {
		ssize_t n = recv(m->fd, buf, sizeof buf, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) return;
			fprintf(stderr, "bt: management receive failed (%s)\n", strerror(errno));
			return;
		}
		if (!n) return;
		event(m, buf, (size_t)n, 0, 0);
		if (m->fd < 0) return;
	}
}
