/* Minimal HCI access for the LE gateway: a raw socket on hciN (no BlueZ userspace on the device). */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct hci;

/* an LE advertising report */
struct hci_adv {
	uint8_t addr[6];	/* as printed (most significant byte first) */
	int addr_type, evt_type, rssi;
	const uint8_t *data;
	size_t len;
};

struct hci *hci_open(int dev);
void hci_close(struct hci *h);
int hci_fd(const struct hci *h);
/* passive scan every interval ms, listening 3/4 of it (the rest is classic Bluetooth's) */
int hci_scan(struct hci *h, int enable, int interval_ms);
/* send one advertisement (non-connectable, data = AD structures) for about duration_ms, then resume */
int hci_advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms);
/* During Wi-Fi setup the peripheral owns the radio instead of the Mesh gateway. */
int hci_peripheral(struct hci *h, const uint8_t *ad, size_t len, const uint8_t *rsp, size_t rsp_len);
/* restart the current advertisement: a new advertising event right away (4.x controllers do not go below
 * 100 ms for non-connectable advertising on their own) */
int hci_advertise_kick(struct hci *h);
int hci_advertise_stop(struct hci *h);
/* read pending events; calls cb for each advertising report; 0 or -1 (device gone) */
int hci_read(struct hci *h, void (*cb)(void *ctx, const struct hci_adv *a), void *ctx);
/* let the kernel's own LE connections work (mgmt Set Low Energy); 0 or -1 */
int hci_kernel_le(int dev);
