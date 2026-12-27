/* Paired phones: link keys and names in /data/lx06/bt/devices (0600 in a 0700 directory), most recent first.
 * One line per device: "AA:BB:CC:DD:EE:FF <key type> <pin length> <32 hex key> <name>". */
#pragma once
#include <stdint.h>

#define BT_MAX_DEVICES 8

struct bt_dev {
	uint8_t addr[6];	/* little-endian, as mgmt */
	uint8_t key_type, pin_len, key[16];
	char name[64];
};

int keys_load(const char *path, struct bt_dev *d, int max);
int keys_save(const char *path, const struct bt_dev *d, int n);
/* insert or update at the front (most recent); returns the new count */
int keys_put(struct bt_dev *d, int n, const struct bt_dev *x);
int keys_find(const struct bt_dev *d, int n, const uint8_t addr[6]);
int keys_remove(struct bt_dev *d, int n, const uint8_t addr[6]);
void bt_addr_str(const uint8_t addr[6], char out[18]);
int bt_addr_parse(const char *s, uint8_t addr[6]);
