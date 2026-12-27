/* MiBeacon (service data 0xFE95) gateway, after the stock mibt_mesh_rtl plugin:
 *
 * - A beacon from an unknown address: _sync.ble_query_dev_list {devices:[{mac, pdid}]} -> authed_devs
 *   [{mac, pdid, did, beaconkey, spec_supported, ttl}] (or denied_devs: someone else's device). Asked again
 *   after ttl. Cached in the cache file (private: beacon keys).
 * - Per spec product: _sync.ble_spec_query_prod {mode, pdid, offset} -> pidrule [{siid, piid, intvl, delta, type}],
 *   eidrule [{siid, eiid, intvl, delta, piids:[{piid, type}]}]. Pages advance by the returned rule count until size.
 * - Per raw product: _sync.ble_query_prod -> upRule [{eid, intvl, delta}] (one page; offset is ignored). Only listed
 *   objects are reportable once rules have arrived; code -7 means no raw reporting rules.
 * - Objects (after legacy AES-CTR for v2/v3 or authenticated AES-CCM for v4/v5): id (2, LE), length (1), data.
 *   siid = id >> 10 & 15,
 *   piid / eiid = (id & 0x1ff) + 1000. With spec_supported=1, a property rule: properties_changed; an event rule:
 *   event_occured with the arguments read in rule order. With spec_supported=0, or when no rule matches, retain
 *   the raw object as _async.ble_event {dev, evt:[{eid, edata}]}.
 * - The cloud has spec rules for some spec_supported=0 products too (the lock). It still wants their raw objects;
 *   subscribers on the speaker also get them decoded, in the same form as everything else (local.report).
 * - _sync.ble_keep_alive (uptype 3) [{did, rssi, ts}] for the devices heard, at most 10 per call.
 * Beacons of mesh devices (frame control bit 7) are left to the mesh side.
 */
#define _GNU_SOURCE
#include "beacon.h"
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "hci.h"

#define MAX_DEVS 48
#define MAX_PRODS 16
#define MAX_RULES 24
#define MAX_ARGS 8
#define DENIED_RETRY_S 3600
#define FAIL_RETRY_S 300
#define KA_INTERVAL_S 600

enum { T_BOOL, T_U8, T_I8, T_U16, T_I16, T_U32, T_I32, T_FLOAT, T_STRING, T_OTHER };
enum { S_NEW, S_ASKING, S_AUTHED, S_DENIED, S_FAILED };

struct prule { int siid, piid, type, intvl; double delta; };
struct erule { int siid, eiid, n, intvl, piid[MAX_ARGS], type[MAX_ARGS]; uint32_t delta; };
struct rrule { unsigned id; int intvl; uint32_t delta; };
struct prod {
	unsigned pdid;
	int state;
	time_t retry;
	char name[128];
	int name_asked;
	int offset, total;
	struct prule p[MAX_RULES];
	struct erule e[MAX_RULES];
	int np, ne;
	int rstate, raw_loaded, nr;
	time_t rretry;
	struct rrule r[MAX_RULES];
};
struct bdev {
	uint8_t addr[6];	/* as printed */
	unsigned pdid;
	int state, spec, heard, rssi;
	time_t retry, seen, expire;
	char did[40];
	uint8_t key[16];
	int have_key, last_cnt;
	time_t muted;	/* the cloud's keepalive filter: not this gateway's device, until then */
	uint32_t last_ext;
	struct { int siid, piid, numeric; char val[24]; double num; time_t t; } last[8];
	struct { int used, len; unsigned id; time_t t; uint8_t data[64]; } last_obj[8];
};

static struct { struct bdev d[MAX_DEVS]; int n; struct prod p[MAX_PRODS]; int np; const char *cache; time_t ka; int ka_intvl; } B;

static const char *type_names[] = { "bool", "uint8", "int8", "uint16", "int16", "uint32", "int32", "float", "string" };
static int type_of(const char *s)
{
	for (int i = 0; s && i < T_OTHER; i++)
		if (!strcmp(s, type_names[i])) return i;
	return T_OTHER;
}
static size_t type_size(int t)
{
	static const size_t sz[] = { 1, 1, 1, 2, 2, 4, 4, 4, 0, 0 };
	return sz[t];
}

static void mac_str(const uint8_t a[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* ---- cache ---- */

static void save(void)
{
	cJSON *j = cJSON_CreateArray();
	for (int i = 0; i < B.n; i++) {
		struct bdev *d = &B.d[i];
		if (d->state != S_AUTHED) continue;
		char mac[18], key[33];
		mac_str(d->addr, mac);
		for (int k = 0; k < 16; k++) snprintf(key + 2 * k, 3, "%02x", d->key[k]);
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "mac", mac);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddStringToObject(x, "beaconkey", key);
		cJSON_AddNumberToObject(x, "spec_supported", d->spec);
		cJSON_AddItemToArray(j, x);
	}
	char *s = cJSON_PrintUnformatted(j), tmp[300];
	cJSON_Delete(j);
	snprintf(tmp, sizeof tmp, "%s.new", B.cache);
	mode_t old = umask(077);
	FILE *f = s ? fopen(tmp, "w") : NULL;
	umask(old);
	if (f) {
		int ok = fputs(s, f) >= 0;
		ok &= fclose(f) == 0;
		if (ok) rename(tmp, B.cache);
	}
	free(s);
}

static int parse_mac(const char *s, uint8_t a[6])
{
	unsigned v[6];
	if (!s || sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return -1;
	for (int i = 0; i < 6; i++) a[i] = (uint8_t)v[i];
	return 0;
}

static int set_key(struct bdev *d, const char *hex)
{
	d->have_key = 0;
	if (!hex) return -1;
	size_t n = strlen(hex);
	if (n != 24 && n != 32) return -1;
	uint8_t raw[16];
	for (size_t i = 0; i < n / 2; i++)
		if (sscanf(hex + 2 * i, "%2hhx", &raw[i]) != 1) return -1;
	if (n == 24) {
		/* Legacy v2/v3: K[0:6] || 8d3d3c97 || K[6:12]. The cache stores this expanded form. */
		memcpy(d->key, raw, 6);
		d->key[6] = 0x8d;
		d->key[7] = 0x3d;
		d->key[8] = 0x3c;
		d->key[9] = 0x97;
		memcpy(d->key + 10, raw + 6, 6);
	} else {
		memcpy(d->key, raw, 16);
	}
	d->have_key = 1;
	return 0;
}

static struct bdev *dev_get(const uint8_t a[6], int create)
{
	for (int i = 0; i < B.n; i++)
		if (!memcmp(B.d[i].addr, a, 6)) return &B.d[i];
	if (!create) return NULL;
	struct bdev *d = NULL;
	if (B.n < MAX_DEVS) {
		d = &B.d[B.n++];
	} else {	/* forget the oldest stranger */
		for (int i = 0; i < B.n; i++)
			if (B.d[i].state != S_AUTHED && (!d || B.d[i].seen < d->seen)) d = &B.d[i];
		if (!d) return NULL;
	}
	memset(d, 0, sizeof *d);
	memcpy(d->addr, a, 6);
	d->last_cnt = -1;
	return d;
}

void beacon_init(const char *cache)
{
	B.cache = cache;
	B.ka = time(NULL) + 30;
	FILE *f = fopen(cache, "r");
	if (!f) return;
	char buf[16384];
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	cJSON *j = cJSON_Parse(buf), *x;
	cJSON_ArrayForEach(x, j) {
		uint8_t a[6];
		const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(x, "did"));
		if (!did || parse_mac(cJSON_GetStringValue(cJSON_GetObjectItem(x, "mac")), a)) continue;
		struct bdev *d = dev_get(a, 1);
		if (!d || set_key(d, cJSON_GetStringValue(cJSON_GetObjectItem(x, "beaconkey")))) continue;
		d->pdid = (unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "pdid"));
		d->spec = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "spec_supported"));
		snprintf(d->did, sizeof d->did, "%s", did);
		d->state = S_AUTHED;
		d->expire = 0;	/* confirm with the cloud when heard */
	}
	cJSON_Delete(j);
	if (B.n) fprintf(stderr, "blegw: %d beacon devices cached\n", B.n);
}

/* ---- cloud lookups ---- */

static struct prod *prod_get(unsigned pdid)
{
	for (int i = 0; i < B.np; i++)
		if (B.p[i].pdid == pdid) return &B.p[i];
	if (B.np == MAX_PRODS) return NULL;
	struct prod *p = &B.p[B.np++];
	memset(p, 0, sizeof *p);
	p->pdid = pdid;
	return p;
}

static void rules_done(cJSON *res, cJSON *err, intptr_t arg);

static void name_done(cJSON *res, cJSON *err, intptr_t arg)
{
	(void)err;
	struct prod *p = &B.p[arg];
	const cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(res, "device_name")) {
		if ((unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "pdid")) != p->pdid) continue;
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(x, "name"));
		if (name) snprintf(p->name, sizeof p->name, "%s", name);
		return;
	}
}

static void prod_name(struct prod *p)
{
	if (!p || p->name_asked) return;
	p->name_asked = 1;
	cJSON *q = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(q, "pdid");
	cJSON_AddItemToArray(a, cJSON_CreateNumber(p->pdid));
	gw_call("_sync.ble_mesh_device_name", q, 0, name_done, p - B.p);
}

static void prod_query(struct prod *p)
{
	cJSON *q = cJSON_CreateObject();
	cJSON_AddNumberToObject(q, "mode", 0);
	cJSON_AddNumberToObject(q, "pdid", p->pdid);
	cJSON_AddNumberToObject(q, "offset", p->offset);
	gw_call("_sync.ble_spec_query_prod", q, 0, rules_done, p - B.p);
}

static void rules_done(cJSON *res, cJSON *err, intptr_t arg)
{
	struct prod *p = &B.p[arg];
	if (!res || err) {
		p->state = S_FAILED;
		p->retry = time(NULL) + FAIL_RETRY_S;
		return;
	}
	const cJSON *prules = cJSON_GetObjectItem(res, "pidrule"), *erules = cJSON_GetObjectItem(res, "eidrule"), *x;
	int page = cJSON_GetArraySize(prules) + cJSON_GetArraySize(erules);
	p->total = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "size"));
	if (!p->offset) p->np = p->ne = 0;
	cJSON_ArrayForEach(x, prules) {
		if (p->np == MAX_RULES) break;
		struct prule *r = &p->p[p->np++];
		r->siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid"));
		r->piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid"));
		r->type = type_of(cJSON_GetStringValue(cJSON_GetObjectItem(x, "type")));
		r->intvl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "intvl"));
		r->delta = cJSON_GetNumberValue(cJSON_GetObjectItem(x, "delta"));
	}
	cJSON_ArrayForEach(x, erules) {
		if (p->ne == MAX_RULES) break;
		struct erule *r = &p->e[p->ne++];
		r->siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid"));
		r->eiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "eiid"));
		r->intvl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "intvl"));
		r->delta = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "delta"));
		r->n = 0;
		const cJSON *a;
		cJSON_ArrayForEach(a, cJSON_GetObjectItem(x, "piids")) {
			if (r->n == MAX_ARGS) break;
			r->piid[r->n] = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(a, "piid"));
			r->type[r->n++] = type_of(cJSON_GetStringValue(cJSON_GetObjectItem(a, "type")));
		}
	}
	/* The stock plugin advances by the number of rules in this page, not by one page at a time. */
	if (page && p->offset + page < p->total) {
		p->offset += page;
		prod_query(p);
		return;
	}
	if (!page && p->offset < p->total) {
		fprintf(stderr, "blegw: beacon product %u: incomplete rules (%d/%d), retrying\n", p->pdid, p->offset, p->total);
		p->state = S_FAILED;
		p->retry = time(NULL) + FAIL_RETRY_S;
		return;
	}
	p->offset += page;
	p->state = S_AUTHED;
	int ttl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "ttl"));
	p->retry = time(NULL) + (ttl >= 60 ? ttl : 1800);
	prod_name(p);
	fprintf(stderr, "blegw: beacon product %u: %d property, %d event rules\n", p->pdid, p->np, p->ne);
}

static void prod_need(unsigned pdid)
{
	struct prod *p = prod_get(pdid);
	if (!p || p->state == S_ASKING || (p->state != S_NEW && time(NULL) < p->retry)) return;
	p->state = S_ASKING;
	p->offset = p->total = 0;
	prod_query(p);
}

/* Raw-object rules are a single upRule array. Unlike spec rules, this API ignores offset. */
static void raw_rules_done(cJSON *res, cJSON *err, intptr_t arg)
{
	struct prod *p = &B.p[arg];
	time_t now = time(NULL);
	if (!res || err) {
		if (err && (int)cJSON_GetNumberValue(cJSON_GetObjectItem(err, "code")) == -7) {
			/* The product exists but has no raw-object rules: do not upload arbitrary objects. */
			p->nr = 0;
			p->raw_loaded = 1;
			p->rstate = S_AUTHED;
			p->rretry = now + 3600;
		} else {
			p->rstate = S_FAILED;
			p->rretry = now + FAIL_RETRY_S;
		}
		return;
	}
	const cJSON *rules = cJSON_GetObjectItem(res, "upRule"), *x;
	p->nr = 0;
	cJSON_ArrayForEach(x, rules) {
		if (p->nr == MAX_RULES) break;
		struct rrule *r = &p->r[p->nr];
		r->id = (unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "eid"));
		r->intvl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "intvl"));
		r->delta = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "delta"));
		if (r->id && r->id <= 0xffff) p->nr++;
	}
	p->raw_loaded = 1;
	p->rstate = S_AUTHED;
	int ttl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "ttl"));
	p->rretry = now + (ttl >= 60 ? ttl : 1800);
	prod_name(p);
	fprintf(stderr, "blegw: beacon product %u: %d raw object rules\n", p->pdid, p->nr);
}

static void raw_need(unsigned pdid)
{
	struct prod *p = prod_get(pdid);
	if (!p || p->rstate == S_ASKING || (p->rstate != S_NEW && time(NULL) < p->rretry)) return;
	p->rstate = S_ASKING;
	cJSON *q = cJSON_CreateObject();
	cJSON_AddNumberToObject(q, "mode", 0);
	cJSON_AddNumberToObject(q, "pdid", pdid);
	cJSON_AddNumberToObject(q, "offset", 0);
	gw_call("_sync.ble_query_prod", q, 0, raw_rules_done, p - B.p);
}

static void auth_done(cJSON *res, cJSON *err, intptr_t arg)
{
	struct bdev *d = &B.d[arg];
	time_t now = time(NULL);
	if (!res || err) {
		d->state = d->have_key ? S_AUTHED : S_FAILED;	/* keep using a cached key */
		d->retry = now + FAIL_RETRY_S;
		d->expire = now + FAIL_RETRY_S;
		return;
	}
	const cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(res, "authed_devs")) {
		uint8_t a[6];
		const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(x, "did"));
		if (parse_mac(cJSON_GetStringValue(cJSON_GetObjectItem(x, "mac")), a) || memcmp(a, d->addr, 6) || !did ||
		    set_key(d, cJSON_GetStringValue(cJSON_GetObjectItem(x, "beaconkey"))))
			continue;
		int was = d->state;
		snprintf(d->did, sizeof d->did, "%s", did);
		d->spec = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "spec_supported"));
		int ttl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "ttl"));
		d->state = S_AUTHED;
		d->expire = now + (ttl >= 60 ? ttl : 1800);
		if (was != S_AUTHED || !d->expire) fprintf(stderr, "blegw: beacon device %02X:%02X, product %u\n", d->addr[4],
								 d->addr[5], d->pdid);
		save();
		prod_need(d->pdid);
		if (!d->spec) raw_need(d->pdid);
		prod_name(prod_get(d->pdid));
		return;
	}
	d->state = S_DENIED;	/* not ours */
	d->have_key = 0;
	d->retry = now + DENIED_RETRY_S;
}

static void dev_ask(struct bdev *d)
{
	char mac[18];
	mac_str(d->addr, mac);
	cJSON *q = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(q, "devices"), *x = cJSON_CreateObject();
	cJSON_AddStringToObject(x, "mac", mac);
	cJSON_AddNumberToObject(x, "pdid", d->pdid);
	cJSON_AddItemToArray(a, x);
	int keep = d->state == S_AUTHED;
	d->state = S_ASKING;
	if (keep) d->state = S_AUTHED, d->expire = time(NULL) + FAIL_RETRY_S;	/* refresh in the background */
	gw_call("_sync.ble_query_dev_list", q, 0, auth_done, d - B.d);
}

/* ---- values ---- */

static cJSON *value_of(int type, const uint8_t *p, size_t n)
{
	if (type == T_STRING) {
		char s[64];
		size_t l = n < sizeof s - 1 ? n : sizeof s - 1;
		memcpy(s, p, l);
		s[l] = 0;
		return cJSON_CreateString(s);
	}
	size_t sz = type == T_OTHER ? n : type_size(type);
	if (n < sz || sz > 4) return NULL;
	uint32_t v = 0;
	for (size_t i = sz; i-- > 0;) v = v << 8 | p[i];
	switch (type) {
	case T_BOOL: return cJSON_CreateBool(v != 0);
	case T_I8: return cJSON_CreateNumber((int8_t)v);
	case T_I16: return cJSON_CreateNumber((int16_t)v);
	case T_I32: return cJSON_CreateNumber((int32_t)v);
	case T_FLOAT: { float f; memcpy(&f, &v, 4); return cJSON_CreateNumber(f); }
	default: return cJSON_CreateNumber(v);
	}
}

/* ---- uploads ---- */

/* the cloud decodes the objects of spec_supported=0 devices itself: the decoded report is for the speaker */
static void report(const struct bdev *d, cJSON *m)
{
	if (d->spec) gw_send(m);
	else gw_report(m);
}

static void up_property(struct bdev *d, const struct prule *r, cJSON *v, int cnt)
{
	char *vs = cJSON_PrintUnformatted(v);
	time_t now = time(NULL);
	int numeric = cJSON_IsNumber(v), slot = -1;
	double num = numeric ? v->valuedouble : 0;
	for (int i = 0; i < 8; i++)
		if (d->last[i].siid == r->siid && d->last[i].piid == r->piid) slot = i;
	if (slot >= 0 && now - d->last[slot].t < r->intvl) {
		int same = vs && !strcmp(d->last[slot].val, vs);
		double change = numeric && d->last[slot].numeric ? num - d->last[slot].num : 0;
		if (change < 0) change = -change;
		/* Like the stock plugin, intvl suppresses duplicates and small deltas; after it any value is reported. */
		if (same || (numeric && d->last[slot].numeric && r->delta > 0 && change < r->delta)) {
			free(vs);
			cJSON_Delete(v);
			return;
		}
	}
	if (slot < 0)
		for (int i = 0; i < 8 && slot < 0; i++)
			if (!d->last[i].siid) slot = i;
	if (slot < 0) slot = 0;
	d->last[slot].siid = r->siid;
	d->last[slot].piid = r->piid;
	d->last[slot].numeric = numeric;
	d->last[slot].num = num;
	snprintf(d->last[slot].val, sizeof d->last[slot].val, "%s", vs ? vs : "");
	d->last[slot].t = now;
	fprintf(stderr, "blegw: beacon %02X:%02X %d.%d = %s\n", d->addr[4], d->addr[5], r->siid, r->piid, vs ? vs : "?");
	free(vs);
	cJSON *m = cJSON_CreateObject(), *a, *x = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "type", 6);
	cJSON_AddStringToObject(m, "method", "properties_changed");
	a = cJSON_AddArrayToObject(m, "params");
	cJSON_AddStringToObject(x, "did", d->did);
	cJSON_AddNumberToObject(x, "siid", r->siid);
	cJSON_AddNumberToObject(x, "piid", r->piid);
	cJSON_AddItemToObject(x, "value", v);
	cJSON_AddNumberToObject(x, "tid", cnt);
	cJSON_AddItemToArray(a, x);
	report(d, m);
}

/* Return nonzero when a new object should be uploaded. Delta is evaluated inside intvl, as in the stock plugin. */
static int object_allow(struct bdev *d, unsigned id, const uint8_t *p, size_t n, int intvl, uint32_t delta)
{
	if (intvl <= 0 || n > 64) return 1;
	time_t now = time(NULL);
	int slot = -1;
	for (int i = 0; i < 8; i++)
		if (d->last_obj[i].used && d->last_obj[i].id == id) slot = i;
	if (slot >= 0 && now - d->last_obj[slot].t < intvl && d->last_obj[slot].len == (int)n) {
		const uint8_t *old = d->last_obj[slot].data;
		if (!memcmp(old, p, n)) return 0;
		size_t off = n > 4 ? n - 4 : 0;
		if (delta && !memcmp(old, p, off)) {
			uint32_t nv = 0, ov = 0;
			for (size_t i = 0; i + off < n && i < 4; i++) {
				nv |= (uint32_t)p[off + i] << (8 * i);
				ov |= (uint32_t)old[off + i] << (8 * i);
			}
			uint32_t change = nv > ov ? nv - ov : ov - nv;
			if (change < delta) return 0;
		}
	}
	if (slot < 0)
		for (int i = 0; i < 8 && slot < 0; i++)
			if (!d->last_obj[i].used) slot = i;
	if (slot < 0) slot = 0;
	d->last_obj[slot].used = 1;
	d->last_obj[slot].id = id;
	d->last_obj[slot].len = (int)n;
	d->last_obj[slot].t = now;
	memcpy(d->last_obj[slot].data, p, n);
	return 1;
}

static void up_event(struct bdev *d, const struct erule *r, const uint8_t *p, size_t n, int cnt, unsigned id)
{
	/* the raw upload of the same object keeps its own record */
	if (!object_allow(d, d->spec ? id : id | 0x10000, p, n, r->intvl, r->delta)) return;
	cJSON *m = cJSON_CreateObject(), *pa, *args;
	cJSON_AddNumberToObject(m, "type", 6);
	cJSON_AddStringToObject(m, "method", "event_occured");
	pa = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(pa, "did", d->did);
	cJSON_AddNumberToObject(pa, "siid", r->siid);
	cJSON_AddNumberToObject(pa, "eiid", r->eiid);
	cJSON_AddNumberToObject(pa, "tid", cnt);
	cJSON_AddNumberToObject(pa, "ts", (double)time(NULL));
	args = cJSON_AddArrayToObject(pa, "arguments");
	size_t off = 0;
	for (int i = 0; i < r->n; i++) {
		if (off > n || r->type[i] == T_OTHER) goto invalid;
		size_t sz = r->type[i] == T_STRING ? strnlen((const char *)p + off, n - off) : type_size(r->type[i]);
		cJSON *v = off + sz <= n ? value_of(r->type[i], p + off, sz) : NULL;
		if (!v) goto invalid;
		cJSON *x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "piid", r->piid[i]);
		cJSON_AddItemToObject(x, "value", v);
		cJSON_AddItemToArray(args, x);
		off += sz;
	}
	fprintf(stderr, "blegw: beacon %02X:%02X event %d.%d (%d arguments)\n", d->addr[4], d->addr[5], r->siid, r->eiid,
		cJSON_GetArraySize(args));
	report(d, m);
	return;
invalid:
	cJSON_Delete(m);	/* do not upload a partial argument list */
}

static void up_raw(struct bdev *d, unsigned id, const uint8_t *p, size_t n, int cnt)
{
	char mac[18], *hex = malloc(2 * n + 1);
	if (!hex) return;
	mac_str(d->addr, mac);
	hex[0] = 0;
	for (size_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", p[i]);
	cJSON *m = cJSON_CreateObject(), *pa, *dev, *evt, *e = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "_async.ble_event");
	pa = cJSON_AddObjectToObject(m, "params");
	dev = cJSON_AddObjectToObject(pa, "dev");
	cJSON_AddStringToObject(dev, "did", d->did);
	cJSON_AddStringToObject(dev, "mac", mac);
	cJSON_AddNumberToObject(dev, "pdid", d->pdid);
	evt = cJSON_AddArrayToObject(pa, "evt");
	cJSON_AddNumberToObject(e, "eid", id);
	cJSON_AddStringToObject(e, "edata", hex);
	free(hex);
	cJSON_AddItemToArray(evt, e);
	cJSON_AddNumberToObject(pa, "frmCnt", cnt);
	cJSON_AddNumberToObject(pa, "gwts", (double)time(NULL));
	fprintf(stderr, "blegw: beacon %02X:%02X object %04x (%zu bytes)\n", d->addr[4], d->addr[5], id, n);
	gw_send(m);
}

static int objects_valid(const uint8_t *p, size_t n)
{
	if (n < 3) return 0;
	while (n) {
		if (n < 3) return 0;
		size_t l = p[2];
		if (3 + l > n) return 0;
		p += 3 + l;
		n -= 3 + l;
	}
	return 1;
}

static void raw_object(struct bdev *d, struct prod *pr, unsigned id, const uint8_t *p, size_t n, int cnt)
{
	const struct rrule *r = NULL;
	if (pr && pr->raw_loaded) {
		for (int i = 0; i < pr->nr; i++)
			if (pr->r[i].id == id) r = &pr->r[i];
		if (!r) {	/* rules are known and this object is not reportable */
			char hex[41] = "";
			for (size_t i = 0; i < n && i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", p[i]);
			fprintf(stderr, "blegw: beacon %02X:%02X object %04x not reportable: %s\n", d->addr[4], d->addr[5], id, hex);
			return;
		}
	}
	/* Before the first rule reply, preserve the object rather than losing the first event after boot. */
	if (r && !object_allow(d, id, p, n, r->intvl, r->delta)) return;
	up_raw(d, id, p, n, cnt);
}

static void objects(struct bdev *d, const uint8_t *p, size_t n, int cnt)
{
	if (!objects_valid(p, n)) return;
	struct prod *pr = prod_get(d->pdid);
	if (pr && pr->state != S_AUTHED) prod_need(d->pdid);
	if (d->spec) {
		if (pr && (pr->state == S_NEW || pr->state == S_ASKING)) return;	/* rules on the way: the next beacon */
	} else if (pr && pr->rstate != S_AUTHED) {
		raw_need(d->pdid);
	}
	while (n) {
		unsigned id = p[0] | p[1] << 8;
		size_t l = p[2];
		if (3 + l > n) break;
		const uint8_t *v = p + 3;
		int siid = id >> 10 & 15, xiid = (int)(id & 0x1ff) + 1000, done = 0;
		for (int i = 0; pr && pr->state == S_AUTHED && i < pr->np && !done; i++)
			if (pr->p[i].siid == siid && pr->p[i].piid == xiid) {
				cJSON *val = value_of(pr->p[i].type, v, l);
				if (val) up_property(d, &pr->p[i], val, cnt);
				done = 1;
			}
		for (int i = 0; pr && pr->state == S_AUTHED && i < pr->ne && !done; i++)
			if (pr->e[i].siid == siid && pr->e[i].eiid == xiid) {
				up_event(d, &pr->e[i], v, l, cnt, id);
				done = 1;
			}
		if (!done && d->spec) up_raw(d, id, v, l, cnt);	/* compatibility fallback for an unlisted spec object */
		/* spec_supported=0 devices (for example this lock): the cloud gets the raw object id and payload. */
		if (!d->spec) raw_object(d, pr, id, v, l, cnt);
		p += 3 + l;
		n -= 3 + l;
	}
}

/* ---- beacons ---- */

static int ccm_decrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *in, size_t n, const uint8_t tag[4],
		       uint8_t *out)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	static const uint8_t aad = 0x11;
	int len, ok = c && EVP_DecryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) &&
		      EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_IVLEN, 12, NULL) &&
		      EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_TAG, 4, (void *)tag) &&
		      EVP_DecryptInit_ex(c, NULL, NULL, key, nonce) && EVP_DecryptUpdate(c, NULL, &len, NULL, (int)n) &&
		      EVP_DecryptUpdate(c, NULL, &len, &aad, 1) && EVP_DecryptUpdate(c, out, &len, in, (int)n) > 0;
	EVP_CIPHER_CTX_free(c);
	return ok ? 0 : -1;
}

/* Legacy v2/v3 uses unauthenticated CCM*: AES-CTR with the A1 block 01 || nonce13 || 0001. */
static int legacy_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *in, size_t n, uint8_t *out)
{
	uint8_t iv[16] = { 1 };
	memcpy(iv + 1, nonce, 13);
	iv[15] = 1;
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int len = 0, ok = c && EVP_EncryptInit_ex(c, EVP_aes_128_ctr(), NULL, key, iv) &&
	      EVP_EncryptUpdate(c, out, &len, in, (int)n) >= 0;
	EVP_CIPHER_CTX_free(c);
	return ok ? 0 : -1;
}

static void mibeacon(const struct hci_adv *a, const uint8_t *s, size_t n)
{
	if (n < 5) return;
	unsigned fc = s[0] | s[1] << 8, pdid = s[2] | s[3] << 8, cnt = s[4], ver = fc >> 12;
	if (ver == 5 && (fc & 0x80)) return;	/* a mesh device: the mesh side has it */
	if (ver >= 4 && !(fc & 0x100)) return;	/* not bound to an account (yet); v2/v3 did not define this bit */
	size_t i = 5;
	uint8_t mac[6];	/* little endian, as in the frame */
	if (fc & 0x10) {
		if (n < i + 6) return;
		memcpy(mac, s + i, 6);
		i += 6;
	} else {
		for (int k = 0; k < 6; k++) mac[k] = a->addr[5 - k];
	}
	uint8_t addr[6];
	for (int k = 0; k < 6; k++) addr[k] = mac[5 - k];
	if (fc & 0x20) {
		if (n < i + 1) return;
		uint8_t cap = s[i++];
		if ((cap & 0x18) == 0x18) {
			if (n < i + 2) return;
			i += 2;	/* Combo: last two bytes of the Wi-Fi MAC */
		}
		if (ver == 5 && (cap & 0x20)) {
			if (n < i + 2) return;
			i += 2;	/* I/O capability, v5 only */
		}
	}
	struct bdev *d = dev_get(addr, 1);
	if (!d) return;
	time_t now = time(NULL);
	d->seen = now;
	d->rssi = a->rssi;
	d->pdid = pdid;
	if (d->state == S_AUTHED && now >= d->muted) d->heard = 1;
	/* who is it: ask the cloud (again after ttl) */
	if (gw_online() && d->state != S_ASKING &&
	    ((d->state == S_NEW) || ((d->state == S_DENIED || d->state == S_FAILED) && now >= d->retry) ||
	     (d->state == S_AUTHED && now >= d->expire)))
		dev_ask(d);
	if (!(fc & 0x40) || d->state != S_AUTHED || !d->did[0] || now < d->muted) return;	/* nothing, or not ours */
	uint8_t plain[64];
	const uint8_t *obj = s + i;
	size_t olen = n > i ? n - i : 0;
	uint32_t ext = 0;
	if (fc & 0x08) {
		int bad = 0;
		if (ver < 4) {
			if (!d->have_key || olen < 4 + 3 || olen - 4 > sizeof plain) return;
			const uint8_t *e = s + n - 4;
			ext = e[0] | e[1] << 8 | (uint32_t)e[2] << 16;
			if ((int)cnt == d->last_cnt && ext == d->last_ext) return;
			uint8_t nonce[13];
			memcpy(nonce, s, 5);
			memcpy(nonce + 5, e, 3);
			memcpy(nonce + 8, mac, 5);
			bad = legacy_decrypt(d->key, nonce, obj, olen - 4, plain);
			obj = plain;
			olen -= 4;
		} else {
			if (!d->have_key || olen < 7 + 3 || olen - 7 > sizeof plain) return;
			const uint8_t *e = s + n - 7;
			ext = e[0] | e[1] << 8 | (uint32_t)e[2] << 16;
			if ((int)cnt == d->last_cnt && ext == d->last_ext) return;
			uint32_t counter = (uint32_t)cnt | ext << 8, last = (uint32_t)d->last_cnt | d->last_ext << 8;
			if (ver == 5 && d->last_cnt >= 0 && counter < last) return;	/* authenticated replay window */
			uint8_t nonce[12];
			memcpy(nonce, mac, 6);
			memcpy(nonce + 6, s + 2, 3);
			memcpy(nonce + 9, e, 3);
			bad = ccm_decrypt(d->key, nonce, obj, olen - 7, e + 3, plain);
			obj = plain;
			olen -= 7;
		}
		if (bad) {
			static time_t told;
			if (now - told > 60) fprintf(stderr, "blegw: beacon %02X:%02X does not decrypt\n", addr[4], addr[5]);
			told = now;
			return;
		}
	} else if ((int)cnt == d->last_cnt) {
		return;
	}
	/* Legacy encryption is unauthenticated, so a complete TLV check must precede counter updates and uploads. */
	if (!objects_valid(obj, olen)) return;
	d->last_cnt = (int)cnt;
	d->last_ext = ext;
	objects(d, obj, olen, (int)cnt);
}

void beacon_on_adv(void *ctx, const struct hci_adv *a)
{
	(void)ctx;
	for (size_t off = 0; off + 1 < a->len;) {
		size_t l = a->data[off];
		if (!l || off + 1 + l > a->len) break;
		const uint8_t *d = a->data + off + 2;
		if (a->data[off + 1] == 0x16 && l - 1 >= 2 + 5 && d[0] == 0x95 && d[1] == 0xfe) mibeacon(a, d + 2, l - 3);
		off += 1 + l;
	}
}

/* keepalive answer: {"intvl":s, "delta":s, "filter":[{"did", "mac", "desc", "ttl"}]}: the filtered devices
 * belong to another gateway (or none): stop reporting them for ttl */
static void ka_done(cJSON *res, cJSON *err, intptr_t arg)
{
	(void)arg;
	gw_log_reply("_sync.ble_keep_alive", res, err);
	int iv = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "intvl"));
	if (iv >= 60 && iv <= 86400) B.ka_intvl = iv;
	const cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(res, "filter")) {
		uint8_t a[6];
		int ttl = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "ttl"));
		struct bdev *d = parse_mac(cJSON_GetStringValue(cJSON_GetObjectItem(x, "mac")), a) ? NULL : dev_get(a, 0);
		if (!d) continue;
		d->muted = time(NULL) + (ttl > 0 ? ttl : 3600);
		d->heard = 0;
		fprintf(stderr, "blegw: beacon %02X:%02X filtered by the cloud for %d s (%s)\n", d->addr[4], d->addr[5], ttl,
			cJSON_GetStringValue(cJSON_GetObjectItem(x, "desc")) ?: "");
	}
}

void beacon_tick(void)
{
	time_t now = time(NULL);
	/* the rules of known devices ahead of time: the first door opened after boot must be understood too */
	for (int i = 0; i < B.n && gw_online(); i++) {
		if (B.d[i].state != S_AUTHED) continue;
		const struct prod *p = prod_get(B.d[i].pdid);
		if (p && p->state != S_AUTHED) prod_need(p->pdid);
	}
	if (now < B.ka) return;
	B.ka = now + (B.ka_intvl ? B.ka_intvl : KA_INTERVAL_S);
	if (!gw_online()) return;
	cJSON *a = cJSON_CreateArray();
	for (int i = 0; i < B.n; i++) {
		struct bdev *d = &B.d[i];
		if (d->state != S_AUTHED || !d->heard) continue;
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "rssi", d->rssi);
		cJSON_AddNumberToObject(x, "ts", (double)d->seen);
		cJSON_AddItemToArray(a, x);
		d->heard = 0;
		fprintf(stderr, "blegw: keepalive %02X:%02X rssi %d\n", d->addr[4], d->addr[5], d->rssi);
		if (cJSON_GetArraySize(a) == 10) {
			gw_call("_sync.ble_keep_alive", a, 3, ka_done, 0);
			a = cJSON_CreateArray();
		}
	}
	if (cJSON_GetArraySize(a)) gw_call("_sync.ble_keep_alive", a, 3, ka_done, 0);
	else cJSON_Delete(a);
}

cJSON *beacon_property(const char *did, int siid, int piid)
{
	time_t now = time(NULL);
	for (int i = 0; i < B.n; i++) {
		const struct bdev *d = &B.d[i];
		if (d->state != S_AUTHED || !d->spec || !d->did[0] || now < d->muted || strcmp(did, d->did)) continue;
		for (int j = 0; j < 8; j++) {
			if (d->last[j].siid != siid || d->last[j].piid != piid) continue;
			if (now < d->last[j].t || now - d->last[j].t > 900) return NULL;
			if (d->last[j].numeric) return cJSON_CreateNumber(d->last[j].num);
			if (!strcmp(d->last[j].val, "true")) return cJSON_CreateTrue();
			if (!strcmp(d->last[j].val, "false")) return cJSON_CreateFalse();
		}
	}
	return NULL;
}

void beacon_catalog(cJSON *arr)
{
	time_t now = time(NULL);
	for (int i = 0; i < B.n; i++) {
		const struct bdev *d = &B.d[i];
		if (d->state != S_AUTHED || !d->did[0]) continue;
		const struct prod *p = prod_get(d->pdid);
		cJSON *x = cJSON_CreateObject(), *properties = cJSON_CreateArray();
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		cJSON_AddStringToObject(x, "type", "beacon");
		cJSON_AddBoolToObject(x, "online", d->seen && now - d->seen <= 3600);
		if (p && p->name[0]) cJSON_AddStringToObject(x, "name", p->name);
		if (p && d->spec && p->state == S_AUTHED) {
			for (int j = 0; j < p->np; j++) {
				const struct prule *r = &p->p[j];
				cJSON *v = cJSON_CreateObject();
				cJSON_AddNumberToObject(v, "siid", r->siid);
				cJSON_AddNumberToObject(v, "piid", r->piid);
				cJSON_AddStringToObject(v, "format", r->type == T_BOOL ? "bool" : r->type == T_FLOAT ? "float" :
					r->type == T_STRING ? "string" : r->type < T_STRING ? "integer" : "unknown");
				cJSON_AddItemToArray(properties, v);
			}
		}
		cJSON_AddItemToObject(x, "properties", properties);
		cJSON_AddItemToArray(arr, x);
	}
}

void beacon_device_list(cJSON *arr)
{
	time_t now = time(NULL);
	for (int i = 0; i < B.n; i++) {
		const struct bdev *d = &B.d[i];
		if (d->state != S_AUTHED || !d->did[0]) continue;
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		cJSON_AddStringToObject(x, "type", "beacon");
		cJSON_AddBoolToObject(x, "online", d->seen && now - d->seen <= 3600);
		if (d->rssi) cJSON_AddNumberToObject(x, "rssi", d->rssi);
		const struct prod *p = prod_get(d->pdid);
		if (p && p->name[0]) cJSON_AddStringToObject(x, "name", p->name);
		cJSON_AddItemToArray(arr, x);
	}
}
