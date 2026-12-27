/* Linux Bluetooth management interface (HCI_CHANNEL_CONTROL), as used by the kernel's generic
 * Bluetooth API. The controller, its link layer, pairing (SSP) and L2CAP stay in the kernel; lx06-bt
 * sets the classic state, answers pairing confirmations and keeps the link keys. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#define MGMT_SETTING_POWERED       (1u << 0)
#define MGMT_SETTING_CONNECTABLE   (1u << 1)
#define MGMT_SETTING_FAST_CONN     (1u << 2)
#define MGMT_SETTING_DISCOVERABLE  (1u << 3)
#define MGMT_SETTING_BONDABLE      (1u << 4)
#define MGMT_SETTING_SSP           (1u << 6)
#define MGMT_SETTING_BREDR         (1u << 7)
#define MGMT_SETTING_LE            (1u << 9)
#define MGMT_SETTING_SECURE_CONN   (1u << 11)

/* events passed to on_event */
#define MGMT_EV_NEW_LINK_KEY 0x0009
#define MGMT_EV_DEVICE_CONNECTED 0x000b
#define MGMT_EV_DEVICE_DISCONNECTED 0x000c
#define MGMT_EV_PIN_CODE_REQUEST 0x000e
#define MGMT_EV_USER_CONFIRM_REQUEST 0x000f
#define MGMT_EV_USER_PASSKEY_REQUEST 0x0010
#define MGMT_EV_AUTH_FAILED 0x0011

#define BDADDR_BREDR 0

/* one stored BR/EDR link key (struct mgmt_link_key_info, 25 bytes on the wire) */
struct mgmt_link_key { uint8_t addr[6]; uint8_t type, key_type, val[16], pin_len; };

#define MGMT_QUEUE 8

struct mgmt {
	int fd;
	int index;
	uint32_t supported, current;
	uint8_t addr[6];	/* controller address, little-endian as on the wire */
	void (*on_event)(void *ctx, uint16_t ev, const uint8_t *p, size_t n);
	void *ctx;
	/* events that arrived while a command waited for its completion */
	int qn;
	uint16_t qev[MGMT_QUEUE];
	size_t qlen[MGMT_QUEUE];
	uint8_t q[MGMT_QUEUE][320];
};

/* opens the control channel and binds to any controller index; 0 or -1 */
int mgmt_open(struct mgmt *m);
void mgmt_close(struct mgmt *m);
/* blocking management commands (bounded): 0 on success, a positive mgmt status or -1 */
int mgmt_read_info(struct mgmt *m);
int mgmt_set_connectable(struct mgmt *m, int on);
int mgmt_set_discoverable(struct mgmt *m, int on);
int mgmt_set_bondable(struct mgmt *m, int on);
/* interlaced page scan every 160 ms: phones still connect while LE scanning takes most of the radio */
int mgmt_set_fast_connectable(struct mgmt *m, int on);
int mgmt_set_ssp(struct mgmt *m, int on);
int mgmt_set_secure_conn(struct mgmt *m, int on);
int mgmt_set_io_capability(struct mgmt *m, uint8_t cap);	/* 3 = NoInputNoOutput */
int mgmt_set_dev_class(struct mgmt *m, uint8_t major, uint8_t minor);
int mgmt_set_local_name(struct mgmt *m, const char *name);
int mgmt_add_uuid16(struct mgmt *m, uint16_t uuid, uint8_t svc_hint);
int mgmt_load_link_keys(struct mgmt *m, const struct mgmt_link_key *k, int n);
int mgmt_user_confirm(struct mgmt *m, const uint8_t addr[6], uint8_t type, int accept);
int mgmt_pin_code_neg(struct mgmt *m, const uint8_t addr[6], uint8_t type);
int mgmt_disconnect(struct mgmt *m, const uint8_t addr[6], uint8_t type);
int mgmt_unpair(struct mgmt *m, const uint8_t addr[6], uint8_t type);
/* non-blocking management event handling after poll(); queued events first */
int mgmt_pollfd(const struct mgmt *m, struct pollfd *p);
int mgmt_pending(const struct mgmt *m);
void mgmt_handle(struct mgmt *m);
