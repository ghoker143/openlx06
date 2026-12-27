#pragma once
#include "hci.h"
#include <cjson/cJSON.h>

struct candidate {
	uint8_t uuid[16], mac[6];
	unsigned pid;
	int rssi;
	/* the advertiser to connect to for provisioning (most significant byte first, HCI address type);
	 * connectable: seen in a connectable advertisement */
	uint8_t addr[6];
	int addr_type, connectable;
};

struct discovery {
	long long deadline, id, valid_until;
	int threshold, count;
	struct candidate nodes[10];
};

int discovery_start(struct discovery *s, long long id, const cJSON *params, long long now);
void discovery_receive(struct discovery *s, const struct hci_adv *adv, long long now);
cJSON *discovery_result(const struct discovery *s, const char *(*name)(unsigned));
const struct candidate *discovery_find(const struct discovery *s, const char *uuid, long long now);
