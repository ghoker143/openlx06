/* One bounded scan on the gateway's existing passive LE stream. No key,
 * address allocation or persistence until an explicit bind request. */
#include "discovery.h"
#include <stdio.h>
#include <string.h>

static int option(const cJSON *p, const char *k, int def, int lo, int hi)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(p, k);
	if (!v) return def;
	return cJSON_IsNumber(v) && v->valuedouble == v->valueint && v->valueint >= lo && v->valueint <= hi
		? v->valueint : lo - 1;
}

int discovery_start(struct discovery *s, long long id, const cJSON *params, long long now)
{
	if (s->deadline) return -32001;
	int timeout = option(params, "scan_timeout", 20, 1, 30);
	int min = option(params, "rssi_threshold", -90, -127, 20);
	if (!cJSON_IsObject(params) || timeout < 1 || min < -127 ||
	    option(params, "mesh_flag", 1, 1, 1) != 1 || option(params, "combo_flag", 0, 0, 0) != 0 ||
	    option(params, "link_type", 3, 3, 3) != 3) return -32602;
	*s = (struct discovery){ .id = id, .deadline = now + timeout * 1000, .threshold = min };
	return 0;
}

static void remember(struct discovery *s, struct candidate c)
{
	int weakest = 0;
	for (int i = 0; i < s->count; i++) {
		struct candidate *old = &s->nodes[i];
		if (!memcmp(old->uuid, c.uuid, 16)) {
			old->rssi = (7 * old->rssi + c.rssi) / 8;
			if (c.connectable && !old->connectable) {
				memcpy(old->addr, c.addr, 6);
				old->addr_type = c.addr_type;
				old->connectable = 1;
			}
			return;
		}
		if (old->rssi < s->nodes[weakest].rssi) weakest = i;
	}
	if (s->count < 10) s->nodes[s->count++] = c;
	else if (c.rssi > s->nodes[weakest].rssi + 5) s->nodes[weakest] = c;
}

void discovery_receive(struct discovery *s, const struct hci_adv *a, long long now)
{
	if (now >= s->deadline || a->rssi < s->threshold || a->rssi > 20) return;
	for (size_t i = 0; i < a->len;) {
		size_t n = a->data[i++];
		if (!n || n > a->len - i) break;
		const uint8_t *p = a->data + i;
		i += n;
		struct candidate c = { .rssi = a->rssi, .addr_type = a->addr_type,
				       .connectable = a->evt_type == 0 || a->evt_type == 1 };
		memcpy(c.mac, a->addr, 6);
		memcpy(c.addr, a->addr, 6);
		if (p[0] == 0x2b && (n == 20 || n == 24) && p[1] == 0) {
			/* Unprovisioned Device beacon, with or without URI hash. */
			memcpy(c.uuid, p + 2, 16);
			if (!memcmp(c.uuid, (uint8_t[16]){0}, 16)) continue;
			if (!memcmp(c.uuid, (uint8_t[]){3,0x8f}, 2) && !memcmp(c.uuid + 4, (uint8_t[6]){0}, 6)) {
				c.pid = c.uuid[2] << 8 | c.uuid[3];
				for (int j = 0; j < 6; j++) c.mac[j] = c.uuid[15-j];
			}
		} else if (p[0] == 0x16 && n >= 10 && p[1] == 0x95 && p[2] == 0xfe) {
			unsigned fc = p[3] | p[4] << 8;
			/* v5 Mesh has its own state in the final LE16. Bound lamps also
			 * advertise with the ordinary MiBeacon account bit clear (5490). */
			if ((fc & 0xf080) != 0x5080 || !(fc & 0x0400) || ((p[n-2] | p[n-1] << 8) & 0xfffc)) continue;
			size_t pos = 8;
			if (fc & 0x10) {
				if (n < 16) continue;
				for (int j = 0; j < 6; j++) c.mac[j] = p[13-j];
				pos += 6;
			}
			if (fc & 0x20) {
				if (pos >= n - 2) continue;
				unsigned cap = p[pos++];
				if ((cap & 0x18) == 0x18) pos += 2;
				if (cap & 0x20) pos += 2;
			}
			if (pos + ((fc & 8) ? 7 : 0) + ((fc & 0x40) ? 3 : 0) > n - 2) continue;
			c.pid = p[5] | p[6] << 8;
			if (!c.pid) continue;
			c.uuid[0] = 3; c.uuid[1] = 0x8f;
			c.uuid[2] = p[6]; c.uuid[3] = p[5];
			for (int j = 0; j < 6; j++) c.uuid[10+j] = c.mac[5-j];
		} else continue;
		remember(s, c);
	}
}

static void uuid_text(const struct candidate *c, char uuid[33])
{
	for (int j = 0; j < 16; j++) snprintf(uuid + 2*j, 3, "%02x", c->uuid[j]);
}

const struct candidate *discovery_find(const struct discovery *s, const char *uuid, long long now)
{
	if (!uuid || s->deadline || now >= s->valid_until) return NULL;
	for (int i = 0; i < s->count; i++) {
		char text[33];
		uuid_text(&s->nodes[i], text);
		if (!strcmp(text, uuid)) return &s->nodes[i];
	}
	return NULL;
}

cJSON *discovery_result(const struct discovery *s, const char *(*name)(unsigned))
{
	cJSON *arr = cJSON_CreateArray();
	for (int i = 0; i < s->count; i++) {
		const struct candidate *c = &s->nodes[i];
		const uint8_t *m = c->mac;
		char uuid[33], mac[18];
		uuid_text(c, uuid);
		snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "friendly_name", name(c->pid));
		cJSON_AddStringToObject(o, "uuid", uuid);
		cJSON_AddNumberToObject(o, "pid", c->pid);
		cJSON_AddStringToObject(o, "mac", mac);
		cJSON_AddItemToArray(arr, o);
	}
	return arr;
}
