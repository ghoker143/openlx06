/* lx06-blegw gateway daemon: the Mi Home account's Bluetooth Mesh devices behind lx06-miot (the stock
 * mibt_mesh_rtl role).
 *
 * - Keys: _sync.ble_mesh_ctl_info from the cloud (cached in gw.keys for offline starts).
 * - Devices are learned on demand, not from the stock plugin's database: a cloud request for an unknown did
 *   (we own all sub-device dids on the bus) or a message from an unknown mesh address triggers
 *   _sync.ble_mesh_query_dev, and a new product _sync.ble_mesh_format_rules; both persist in gw.devices.
 * - get/set_properties items become mesh messages per the product's rules (the rule's last field is the
 *   status opcode): "8204" Generic OnOff (8201 get, 8202 set), "824E" Light Lightness (824B / 824C), "8266"
 *   Light CTL Temperature (8261 / 8264), "C5" Xiaomi vendor model (C1 get [siid piid], C3 set [siid piid
 *   value-u32-LE tid type], status C5/CE [siid piid value-u32 tid type] or [siid piid value(1-4)]; type 1 bool,
 *   2 float, 0 integer). SIG rules use primary address + element index; the stock vendor-C5 path keeps the primary
 *   address. Messages are retransmitted until the matching element's status comes back.
 * - action (stock mible_mesh_rpc_action): CA 8F03 [siid][aiid][tid] then per "in" argument [piid][value], the
 *   value as wide as its format rule (bool/u8/i8 1, u16/i16 2, u32/i32/float 4, LE; 8 bytes at most, a single
 *   argument padded to 8); the device acks with CB 8F03 [siid][aiid][tid] (no output values). Arguments are
 *   the device-side form [{"piid":..,"value":..}]; group dids are not supported.
 * - Status messages nobody waited for (a wall switch, another controller) go up as properties_changed.
 * - _sync.ble_mesh_keep_alive: first contact in a cloud session (uptype 1), then periodic (2).
 * - MiBeacon devices: beacon.c.
 * - The app's "Bluetooth gateway" switch: bt_gateway_status -> {"gateway_status":"enable"|"disable"},
 *   bt_gateway_enable / bt_gateway_disable -> ["ok"] (stock miio_helper: starts / stops the mesh plugin);
 *   kept in /data/lx06/bt_gateway ("0": off), on by default. Off: no mesh control, no beacons.
 * - Adding devices (stock miio_helper flow): _local.miot_device_scan {..} -> "ok", later
 *   _local.miot_device_scan_result [candidates]; then _local.miot_bind_device {"uuid": ".."} (or "uuids": [..],
 *   none = every candidate of the last scan, as stock) -> "ok", later _local.miot_bind_device_result
 *   {"succeeded": [..], "failed": [..]} with the request's id. Each candidate is provisioned in turn over a
 *   kernel L2CAP ATT socket (prov.c); our raw scan pauses while the kernel connects (it scans itself for the
 *   connection and would get Command Disallowed next to ours).
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <openssl/crypto.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "beacon.h"
#include "discovery.h"
#include "gw.h"
#include "hci.h"
#include "mesh.h"
#include "pb_adv.h"
#include "prov.h"

#define MAX_DEVS 64
#define MAX_PRODS 16
#define MAX_RULES 64
#define MAX_ITEMS 32
#define REQ_TIMEOUT_MS 8000	/* lx06-miot gives up after 10 s */
#define TX_RETRY_MS 300
#define TX_TRIES 12
#define TX_BUSY_MS 100	/* the mesh layer could not take it: a long message is on its way */
#define ACTION_AIR_MS 5000
#define CALL_TIMEOUT_MS 30000
#define LOOKUP_RETRY_S 600
#define KA_DEFAULT_S 600
#define KA_RETRY_MS 5000
#define KA_BATCH 10

/* MIoT error codes */
#define E_NODEV -704042011	/* device not found / offline */
#define E_NOPROP -704040002	/* property not found */
#define E_TIMEOUT -704083036	/* no answer from the device */
#define E_VALUE -704220043	/* bad value */
#define E_UNSUPPORTED -4003
#define E_PARAM -4006
#define E_SUPERSEDED -32002

enum { F_BOOL, F_U8, F_U16, F_U32, F_I8, F_I16, F_I32, F_FLOAT, F_STRING, F_U64, F_I64, F_OTHER };
enum { L_NONE, L_LOADING, L_OK, L_FAILED };

struct rule { int siid, piid, fmt, index; unsigned op; };
struct prod {
	unsigned pdid;
	int state, offset, name_asked;
	time_t retry;
	char name[128];
	struct rule r[MAX_RULES];
	int n;
};
struct dev {
	uint16_t addr;
	int ele, state;
	char did[40];
	unsigned pdid;
	uint64_t net_id, app_id;
	int have_pair;
	time_t retry, seen;
	int rssi, ttl, heard;	/* new traffic since the last submission */
	int reported;		/* first keepalive acknowledged in this session */
	uint32_t ka_batch;	/* nonzero while waiting for the reply */
	long long ka_due;	/* monotonic milliseconds */
};

enum { I_DEV, I_RULES, I_ACTIVE, I_DONE };
struct item {
	char did[40];
	uint16_t dst;
	int siid, piid, set, state, code;
	cJSON *value;		/* set: the value; get: the result */
	struct dev *d;
	const struct rule *r;
	uint8_t msg[384];
	size_t msglen;
	int tries;
	long long next_tx;
};
struct req {
	cJSON *id;
	int set, n;
	struct item it[MAX_ITEMS];
	long long start, deadline;
	struct req *next;
};

enum { A_DEV, A_RULES, A_ACTIVE, A_DONE };
struct action_req {
	cJSON *id;
	char did[40];
	struct dev *d;
	uint16_t dst;
	int siid, aiid, state, code, tries;
	cJSON *in;		/* [{"piid":..,"value":..}] */
	uint8_t msg[12];
	size_t msglen;
	long long start, deadline, next_tx;
	struct action_req *next;
};

struct call {
	long long id, deadline;
	void (*cb)(cJSON *result, cJSON *error, intptr_t arg);
	intptr_t arg;
	struct call *next;
};

static struct {
	const struct gw_opts *o;
	struct hci *h;
	int bus;
	long long bus_retry;
	char gw_did[40];
	int cloud;		/* lx06-miot reports the cloud online */
	uint32_t session;
	int keys_fresh;		/* ctl_info fetched in this cloud session */
	long long keys_retry;
	struct dev dev[MAX_DEVS];
	int ndev;
	struct prod prod[MAX_PRODS];
	int nprod;
	struct req *reqs;
	struct action_req *actions;
	struct call *calls;
	long long next_id;
	uint8_t tid;
	uint32_t ka_batch;
	int ka_interval;
	int enabled;
	struct discovery scan;
	struct {
		struct pb_link link;
		long long id, until;
		int invited, complete;
		uint8_t caps[12];
	} probe;
	struct {
		long long id, gen;
		int active, fd, connecting, scan_paused, next, count;
		struct candidate list[10];
		struct prov p;
		cJSON *succeeded, *failed;
	} bind;
	cJSON *key_doc;
	int key_stage, key_pages;
	time_t pub_next;
} G;

#define ENABLE_FILE "/data/lx06/bt_gateway"


static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* ---- files ---- */

static cJSON *read_json(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	char *buf = malloc(1 << 18);
	size_t n = buf ? fread(buf, 1, (1 << 18) - 1, f) : 0;
	fclose(f);
	if (!buf) return NULL;
	buf[n] = 0;
	cJSON *j = cJSON_Parse(buf);
	free(buf);
	return j;
}

static void write_json(const char *path, const cJSON *j)
{
	char tmp[300], *s = cJSON_PrintUnformatted(j);
	snprintf(tmp, sizeof tmp, "%s.new", path);
	mode_t old = umask(077);
	FILE *f = s ? fopen(tmp, "w") : NULL;
	umask(old);
	if (f) {
		int ok = fputs(s, f) >= 0;
		ok &= fflush(f) == 0 && fsync(fileno(f)) == 0;
		ok &= fclose(f) == 0;
		if (ok) rename(tmp, path);
		else remove(tmp);
	}
	free(s);
}

static int fmt_of(const char *s)
{
	static const char *const n[] = { "bool", "uint8", "uint16", "uint32", "int8", "int16", "int32", "float",
					 "string", "uint64", "int64" };
	for (int i = 0; i < 11; i++)
		if (s && !strcmp(s, n[i])) return i;
	return F_OTHER;
}
static const char *fmt_name(int f)
{
	static const char *const n[] = { "bool", "uint8", "uint16", "uint32", "int8", "int16", "int32", "float",
					 "string", "uint64", "int64", "?" };
	return n[f < 0 || f > F_OTHER ? F_OTHER : f];
}

static struct prod *prod_get(unsigned pdid, int create)
{
	for (int i = 0; i < G.nprod; i++)
		if (G.prod[i].pdid == pdid) return &G.prod[i];
	if (!create || G.nprod == MAX_PRODS) return NULL;
	struct prod *p = &G.prod[G.nprod++];
	memset(p, 0, sizeof *p);
	p->pdid = pdid;
	return p;
}

/* rules as the cloud sends them: [siid, piid, format, intvl, delta, index, opcode] */
static void prod_add_rules(struct prod *p, const cJSON *rows)
{
	const cJSON *row;
	cJSON_ArrayForEach(row, rows) {
		if (p->n == MAX_RULES) break;
		const char *op = cJSON_GetStringValue(cJSON_GetArrayItem(row, 6));
		struct rule *r = &p->r[p->n];
		r->siid = (int)cJSON_GetNumberValue(cJSON_GetArrayItem(row, 0));
		r->piid = (int)cJSON_GetNumberValue(cJSON_GetArrayItem(row, 1));
		r->fmt = fmt_of(cJSON_GetStringValue(cJSON_GetArrayItem(row, 2)));
		r->index = (int)cJSON_GetNumberValue(cJSON_GetArrayItem(row, 5));
		r->op = op ? (unsigned)strtoul(op, NULL, 16) : 0;
		if (r->siid > 0 && r->piid > 0 && r->op) p->n++;
	}
}

static int json_id(const cJSON *j, uint64_t *out)
{
	if (cJSON_IsNumber(j)) { *out = (uint64_t)j->valuedouble; return 0; }
	if (cJSON_IsString(j) && j->valuestring[0]) {
		char *end;
		unsigned long long v = strtoull(j->valuestring, &end, 16);
		if (!*end) { *out = (uint64_t)v; return 0; }
	}
	return -1;
}

static void json_add_id(cJSON *o, const char *name, uint64_t id)
{
	char s[20];
	snprintf(s, sizeof s, "%016llx", (unsigned long long)id);
	cJSON_AddStringToObject(o, name, s);
}

static void save_devices(void)
{
	cJSON *j = cJSON_CreateObject(), *ds = cJSON_AddArrayToObject(j, "devices"),
	      *ps = cJSON_AddObjectToObject(j, "products");
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		if (d->state != L_OK) continue;
		cJSON *x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "addr", d->addr);
		cJSON_AddNumberToObject(x, "ele", d->ele);
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		if (d->have_pair) {
			json_add_id(x, "net_id", d->net_id);
			json_add_id(x, "app_id", d->app_id);
		}
		cJSON_AddItemToArray(ds, x);
	}
	for (int i = 0; i < G.nprod; i++) {
		struct prod *p = &G.prod[i];
		if (p->state != L_OK) continue;
		char k[16];
		snprintf(k, sizeof k, "%u", p->pdid);
		cJSON *rows = cJSON_AddArrayToObject(ps, k);
		if (p->name[0]) {
			cJSON *ns = cJSON_GetObjectItem(j, "names");
			if (!ns) ns = cJSON_AddObjectToObject(j, "names");
			cJSON_AddStringToObject(ns, k, p->name);
		}
		for (int r = 0; r < p->n; r++) {
			char op[8];
			snprintf(op, sizeof op, "%X", p->r[r].op);
			cJSON *row = cJSON_CreateArray();
			cJSON_AddItemToArray(row, cJSON_CreateNumber(p->r[r].siid));
			cJSON_AddItemToArray(row, cJSON_CreateNumber(p->r[r].piid));
			cJSON_AddItemToArray(row, cJSON_CreateString(fmt_name(p->r[r].fmt)));
			cJSON_AddItemToArray(row, cJSON_CreateNumber(0));
			cJSON_AddItemToArray(row, cJSON_CreateNumber(0));
			cJSON_AddItemToArray(row, cJSON_CreateNumber(p->r[r].index));
			cJSON_AddItemToArray(row, cJSON_CreateString(op));
			cJSON_AddItemToArray(rows, row);
		}
	}
	write_json(G.o->devices, j);
	cJSON_Delete(j);
}

static void load_devices(void)
{
	cJSON *j = read_json(G.o->devices), *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(j, "devices")) {
		const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(x, "did"));
		if (!did || G.ndev == MAX_DEVS) continue;
		struct dev *d = &G.dev[G.ndev++];
		memset(d, 0, sizeof *d);
		d->addr = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "addr"));
		d->ele = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "ele"));
		if (d->ele < 1) d->ele = 1;
		d->pdid = (unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "pdid"));
		if (!json_id(cJSON_GetObjectItem(x, "net_id"), &d->net_id) &&
		    !json_id(cJSON_GetObjectItem(x, "app_id"), &d->app_id))
			d->have_pair = 1;
		snprintf(d->did, sizeof d->did, "%s", did);
		d->state = L_OK;
	}
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(j, "products")) {
		struct prod *p = prod_get((unsigned)strtoul(x->string, NULL, 10), 1);
		if (!p) continue;
		p->n = 0;
		prod_add_rules(p, x);
		p->state = L_OK;
	}
	const cJSON *nx;
	cJSON_ArrayForEach(nx, cJSON_GetObjectItem(j, "names")) {
		struct prod *p = prod_get((unsigned)strtoul(nx->string, NULL, 10), 0);
		const char *name = cJSON_GetStringValue(nx);
		if (p && name) snprintf(p->name, sizeof p->name, "%s", name);
	}
	cJSON_Delete(j);
	if (G.ndev) fprintf(stderr, "blegw: %d mesh devices, %d products cached\n", G.ndev, G.nprod);
}

/* ---- the bus to lx06-miot ---- */

static void bus_send(cJSON *m)
{
	char *s = cJSON_PrintUnformatted(m);
	if (s && G.bus >= 0 && send(G.bus, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
		fprintf(stderr, "blegw: bus send failed (%s)\n", strerror(errno));
	free(s);
}

static void publish_devices(void)
{
	cJSON *m = cJSON_CreateObject(), *pa = cJSON_AddObjectToObject(m, "params");
	cJSON *arr = cJSON_AddArrayToObject(pa, "devices");
	time_t now = time(NULL);
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		if (d->state != L_OK) continue;
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		cJSON_AddStringToObject(x, "type", "mesh");
		int online = d->heard || (d->seen && now - d->seen <= 3600);
		cJSON_AddBoolToObject(x, "online", online);
		if (d->rssi) cJSON_AddNumberToObject(x, "rssi", d->rssi);
		const struct prod *p = prod_get(d->pdid, 0);
		if (p && p->name[0]) cJSON_AddStringToObject(x, "name", p->name);
		cJSON_AddItemToArray(arr, x);
	}
	beacon_device_list(arr);
	cJSON_AddStringToObject(m, "method", "local.device_list");
	bus_send(m);
	cJSON_Delete(m);
}

/* Public, credential-free product and property metadata. */
static cJSON *catalog_export(void)
{
	cJSON *root = cJSON_CreateObject(), *arr = cJSON_CreateArray();
	cJSON_AddNumberToObject(root, "version", 1);
	cJSON_AddItemToObject(root, "devices", arr);
	time_t now = time(NULL);
	for (int i = 0; i < G.ndev; i++) {
		const struct dev *d = &G.dev[i];
		if (d->state != L_OK) continue;
		const struct prod *p = prod_get(d->pdid, 0);
		cJSON *x = cJSON_CreateObject(), *properties = cJSON_CreateArray();
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "pdid", d->pdid);
		cJSON_AddStringToObject(x, "type", "mesh");
		cJSON_AddNumberToObject(x, "addr", d->addr);
		cJSON_AddBoolToObject(x, "online", d->heard || (d->seen && now - d->seen <= 3600));
		if (p && p->name[0]) cJSON_AddStringToObject(x, "name", p->name);
		if (p && p->state == L_OK) {
			for (int j = 0; j < p->n; j++) {
				const struct rule *r = &p->r[j];
				cJSON *v = cJSON_CreateObject();
				cJSON_AddNumberToObject(v, "siid", r->siid);
				cJSON_AddNumberToObject(v, "piid", r->piid);
				cJSON_AddStringToObject(v, "format", r->fmt == F_BOOL ? "bool" : r->fmt == F_FLOAT ? "float" :
					r->fmt == F_STRING ? "string" : r->fmt < F_STRING ? "integer" : "unknown");
				cJSON_AddItemToArray(properties, v);
			}
		}
		cJSON_AddItemToObject(x, "properties", properties);
		cJSON_AddItemToArray(arr, x);
	}
	beacon_catalog(arr);
	return root;
}

/* a request to the cloud (through lx06-miot); params taken over; cb gets the result or the error (or NULL,
 * NULL on timeout / no bus) */
static void cloud_call(const char *method, cJSON *params, void (*cb)(cJSON *, cJSON *, intptr_t), intptr_t arg,
		       int uptype)
{
	if (G.bus < 0) { cJSON_Delete(params); if (cb) cb(NULL, NULL, arg); return; }
	struct call *c = calloc(1, sizeof *c);
	cJSON *m = cJSON_CreateObject();
	if (!c || !m) { free(c); cJSON_Delete(m); cJSON_Delete(params); if (cb) cb(NULL, NULL, arg); return; }
	c->id = G.next_id++;
	c->deadline = now_ms() + CALL_TIMEOUT_MS;
	c->cb = cb;
	c->arg = arg;
	c->next = G.calls;
	G.calls = c;
	cJSON_AddNumberToObject(m, "id", (double)c->id);
	cJSON_AddStringToObject(m, "method", method);
	if (uptype) cJSON_AddNumberToObject(m, "uptype", uptype);
	cJSON_AddItemToObject(m, "params", params);
	bus_send(m);
	cJSON_Delete(m);
}

int gw_online(void) { return G.bus >= 0 && G.cloud && G.enabled; }
void gw_call(const char *method, cJSON *params, int uptype, void (*cb)(cJSON *, cJSON *, intptr_t), intptr_t arg)
{
	cloud_call(method, params, cb, arg, uptype);
}
/* device identifiers out of log lines */
static void mask(cJSON *j)
{
	for (cJSON *x = j ? j->child : NULL, *next; x; x = next) {
		next = x->next;	/* x may be replaced (freed) */
		if (x->string && (!strcmp(x->string, "did") || strstr(x->string, "_did") || !strcmp(x->string, "mac") ||
				  strstr(x->string, "key") || !strcmp(x->string, "token")))
			cJSON_ReplaceItemInObjectCaseSensitive(j, x->string, cJSON_CreateString("*"));
		else if (cJSON_IsObject(x) || cJSON_IsArray(x))
			mask(x);
	}
}

/* the cloud's answer to an upload, logged (device ids masked): the only way to know it was taken */
static void upload_done(cJSON *res, cJSON *err, intptr_t arg)
{
	cJSON *c = cJSON_Duplicate(err ? err : res, 1);
	mask(c);
	char *method = (char *)arg, *s = cJSON_PrintUnformatted(c);
	cJSON_Delete(c);
	if (s && strlen(s) > 300) s[300] = 0;
	fprintf(stderr, "blegw: cloud %s: %s %s\n", method, !res && !err ? "no answer" : err ? "ERROR" : "ok", s ? s : "");
	free(s);
	free(method);
}

void gw_send(cJSON *m)
{
	if (G.bus < 0) { cJSON_Delete(m); return; }
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	struct call *c = calloc(1, sizeof *c);
	if (!c || !method) { free(c); cJSON_Delete(m); return; }
	c->id = G.next_id++;
	c->deadline = now_ms() + CALL_TIMEOUT_MS;
	c->cb = upload_done;
	c->arg = (intptr_t)strdup(method);
	c->next = G.calls;
	G.calls = c;
	cJSON_DeleteItemFromObject(m, "id");
	cJSON_AddNumberToObject(m, "id", (double)c->id);
	bus_send(m);
	cJSON_Delete(m);
}

void gw_report(cJSON *m)
{
	cJSON *out = cJSON_CreateObject();
	cJSON_AddStringToObject(out, "method", "local.report");
	cJSON_AddItemToObject(out, "params", m);
	bus_send(out);
	cJSON_Delete(out);
}

void gw_log_reply(const char *method, cJSON *result, cJSON *error)
{
	upload_done(result, error, (intptr_t)strdup(method));
}

void gw_call_logged(const char *method, cJSON *params, int uptype)
{
	cloud_call(method, params, upload_done, (intptr_t)strdup(method), uptype);
}

static void calls_fail_all(void)
{
	while (G.calls) {
		struct call *c = G.calls;
		G.calls = c->next;
		if (c->cb) c->cb(NULL, NULL, c->arg);
		free(c);
	}
}

/* ---- device and product lookups ---- */

static void advance_all(void);
static void advance_actions(void);

static struct dev *dev_by_did(const char *did)
{
	for (int i = 0; i < G.ndev; i++)
		if (!strcmp(G.dev[i].did, did)) return &G.dev[i];
	return NULL;
}

static struct dev *dev_by_addr(uint16_t a)
{
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		if (d->state == L_OK && a >= d->addr && a < d->addr + (d->ele < 1 ? 1 : d->ele)) return d;
	}
	for (int i = 0; i < G.ndev; i++)	/* a lookup by address still running / failed */
		if (G.dev[i].state != L_OK && !G.dev[i].did[0] && G.dev[i].addr == a) return &G.dev[i];
	return NULL;
}

static void prod_name_done(cJSON *res, cJSON *err, intptr_t arg)
{
	(void)err;
	struct prod *p = &G.prod[arg];
	const cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(res, "device_name")) {
		if ((unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "pdid")) != p->pdid) continue;
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(x, "name"));
		if (name) snprintf(p->name, sizeof p->name, "%s", name);
		save_devices();
		return;
	}
}

static void prod_name(struct prod *p)
{
	if (!p || p->name_asked) return;
	p->name_asked = 1;
	cJSON *q = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(q, "pdid");
	cJSON_AddItemToArray(a, cJSON_CreateNumber(p->pdid));
	cloud_call("_sync.ble_mesh_device_name", q, prod_name_done, p - G.prod, 0);
}

static void rules_done(cJSON *res, cJSON *err, intptr_t arg)
{
	struct prod *p = prod_get((unsigned)arg, 0);
	if (!p) return;
	const cJSON *rows = cJSON_GetObjectItem(res, "value");
	if (!res || err || !cJSON_IsArray(rows)) {
		fprintf(stderr, "blegw: no rules for product %u\n", p->pdid);
		p->state = L_FAILED;
		p->retry = time(NULL) + LOOKUP_RETRY_S;
		advance_all();
		return;
	}
	prod_add_rules(p, rows);
	int total = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "total")), got = cJSON_GetArraySize(rows);
	p->offset += got;
	if (got > 0 && p->offset < total && p->n < MAX_RULES) {	/* more pages */
		cJSON *q = cJSON_CreateObject();
		cJSON_AddNumberToObject(q, "req_type", 0);
		cJSON_AddNumberToObject(q, "pdid", p->pdid);
		cJSON_AddNumberToObject(q, "offset", p->offset);
		cloud_call("_sync.ble_mesh_format_rules", q, rules_done, arg, 0);
		return;
	}
	p->state = L_OK;
	prod_name(p);
	fprintf(stderr, "blegw: product %u: %d rules\n", p->pdid, p->n);
	save_devices();
	advance_all();
}

static void prod_need(unsigned pdid)
{
	struct prod *p = prod_get(pdid, 1);
	if (!p || p->state == L_OK || p->state == L_LOADING) return;
	if (p->state == L_FAILED && time(NULL) < p->retry) return;
	p->state = L_LOADING;
	p->n = 0;
	p->offset = 0;
	cJSON *q = cJSON_CreateObject();
	cJSON_AddNumberToObject(q, "req_type", 0);
	cJSON_AddNumberToObject(q, "pdid", pdid);
	cJSON_AddNumberToObject(q, "offset", 0);
	cloud_call("_sync.ble_mesh_format_rules", q, rules_done, (intptr_t)pdid, 0);
}

static void dev_done(cJSON *res, cJSON *err, intptr_t arg)
{
	struct dev *d = &G.dev[arg];
	const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(res, "did"));
	int addr = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "pri_address"));
	if (!res || err || !did || addr <= 0) {
		d->state = L_FAILED;
		d->retry = time(NULL) + LOOKUP_RETRY_S;
		advance_all();
		return;
	}
	struct dev *other = dev_by_did(did);	/* looked up by address, but known by did (or the reverse) */
	if (other && other != d) {
		other->state = L_FAILED;
		other->did[0] = 0;
		other->retry = time(NULL) + LOOKUP_RETRY_S;
	}
	snprintf(d->did, sizeof d->did, "%s", did);
	d->addr = (uint16_t)addr;
	d->ele = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "ele_num"));
	if (d->ele < 1) d->ele = 1;
	d->pdid = (unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(res, "pdid"));
	const cJSON *pair;
	d->have_pair = 0;
	cJSON_ArrayForEach(pair, cJSON_GetObjectItem(res, "appkey_id_list")) {
		uint64_t app = 0, net = 0;
		if (json_id(cJSON_GetObjectItem(pair, "app_id"), &app) ||
		    json_id(cJSON_GetObjectItem(pair, "net_id"), &net))
			continue;
		d->app_id = app;
		d->net_id = net;
		d->have_pair = 1;
		break;
	}
	d->state = L_OK;
	fprintf(stderr, "blegw: mesh device at %04x, product %u\n", d->addr, d->pdid);
	save_devices();
	prod_need(d->pdid);
	advance_all();
}

static struct dev *dev_slot(void)
{
	for (int i = 0; i < G.ndev; i++)	/* reuse a failed lookup */
		if (G.dev[i].state == L_FAILED && time(NULL) >= G.dev[i].retry) return &G.dev[i];
	if (G.ndev == MAX_DEVS) return NULL;
	struct dev *d = &G.dev[G.ndev++];
	memset(d, 0, sizeof *d);
	return d;
}

static void dev_lookup(struct dev *d, const char *did, int addr)
{
	cJSON *q = cJSON_CreateObject();
	/* A failed slot may have belonged to a different device. */
	if (d->state == L_FAILED) memset(d, 0, sizeof *d);
	if (did) {
		snprintf(d->did, sizeof d->did, "%s", did);
		cJSON_AddStringToObject(q, "did", did);
	} else {
		d->did[0] = 0;
		d->addr = (uint16_t)addr;
		cJSON_AddNumberToObject(q, "uni_address", addr);
	}
	d->state = L_LOADING;
	cloud_call("_sync.ble_mesh_query_dev", q, dev_done, d - G.dev, 0);
}

static int dev_send(const struct dev *d, uint16_t dst, const uint8_t *msg, size_t len)
{
	if (d && d->have_pair) return mesh_send_keys(dst, msg, len, d->net_id, d->app_id);
	return mesh_send(dst, msg, len);
}

/* ---- values ---- */

static cJSON *value_json_bytes(int fmt, const uint8_t *p, size_t n, int type)
{
	if (fmt == F_OTHER) fmt = type == 1 ? F_BOOL : type == 2 ? F_FLOAT : type == 3 ? F_STRING : F_I32;
	if (fmt == F_STRING) {
		char s[65];
		size_t l = n < sizeof s - 1 ? n : sizeof s - 1;
		memcpy(s, p, l);
		s[l] = 0;
		while (l && !s[l - 1]) s[--l] = 0;
		return cJSON_CreateString(s);
	}
	size_t want = fmt == F_U8 || fmt == F_I8 || fmt == F_BOOL ? 1 : fmt == F_U16 || fmt == F_I16 ? 2 :
		      fmt == F_I32 || fmt == F_U32 || fmt == F_FLOAT ? 4 : 8;
	if (n < want) {
		uint8_t b[4];
		if (n > sizeof b) return NULL;
		memset(b, 0, sizeof b);
		memcpy(b, p, n);
		p = b;
		n = sizeof b;
	}
	uint64_t v = 0;
	for (size_t i = 0; i < want && i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
	switch (fmt) {
	case F_BOOL: return cJSON_CreateBool(v != 0);
	case F_I8: return cJSON_CreateNumber((int8_t)v);
	case F_I16: return cJSON_CreateNumber((int16_t)v);
	case F_I32: return cJSON_CreateNumber((int32_t)v);
	case F_FLOAT: { float f; uint32_t u = (uint32_t)v; memcpy(&f, &u, 4); return cJSON_CreateNumber(f); }
	case F_U32: return cJSON_CreateNumber((double)(uint32_t)v);
	case F_OTHER: case F_U8: case F_U16: case F_U64: return cJSON_CreateNumber((double)v);
	case F_I64: return cJSON_CreateNumber((double)(int64_t)v);
	default: return cJSON_CreateNumber((double)v);
	}
}

static int value_raw(int fmt, const cJSON *j, uint32_t *v)
{
	if (fmt == F_BOOL) {
		if (cJSON_IsBool(j)) { *v = cJSON_IsTrue(j); return 0; }
		if (cJSON_IsNumber(j)) { *v = j->valuedouble != 0; return 0; }
		return -1;
	}
	if (!cJSON_IsNumber(j)) return -1;
	double d = j->valuedouble;
	if (fmt == F_FLOAT) { float f = (float)d; memcpy(v, &f, 4); return 0; }
	if (fmt == F_U8 && (d < 0 || d > 255)) return -1;
	if (fmt == F_U16 && (d < 0 || d > 65535)) return -1;
	if (fmt == F_U32 && (d < 0 || d > 4294967295.0)) return -1;
	if (fmt == F_I8 && (d < -128 || d > 127)) return -1;
	if (fmt == F_I16 && (d < -32768 || d > 32767)) return -1;
	if (fmt == F_I32 && (d < -2147483648.0 || d > 2147483647.0)) return -1;
	*v = (uint32_t)(int64_t)d;
	return 0;
}

static int value_wide(int fmt, const cJSON *j, uint8_t *out, size_t *len)
{
	if (fmt == F_U64 || fmt == F_I64) {
		if (!cJSON_IsNumber(j)) return -1;
		double d = j->valuedouble;
		int64_t v = (int64_t)d;
		if (fmt == F_U64 && d < 0) return -1;
		for (int i = 0; i < 8; i++) out[i] = (uint8_t)((uint64_t)v >> (8 * i));
		*len = 8;
		return 0;
	}
	uint32_t v;
	if (value_raw(fmt, j, &v)) return -1;
	for (int i = 0; i < 4; i++) out[i] = (uint8_t)(v >> (8 * i));
	*len = 4;
	return 0;
}

/* ---- requests ---- */

static void build_msg(struct item *it)
{
	const struct rule *r = it->r;
	uint8_t *m = it->msg;
	uint32_t v = 0;
	int elem = r->op == 0xc5 ? 0 : r->index;	/* the stock vendor-C5 path always uses the primary element */
	if (r->index < 0 || r->index >= it->d->ele || it->d->addr + elem >= 0x8000) {
		it->state = I_DONE;
		it->code = E_NOPROP;
		return;
	}
	it->dst = it->d->addr + elem;
	if (it->set && r->fmt != F_STRING && r->fmt != F_U64 && r->fmt != F_I64 &&
	    value_raw(r->fmt, it->value, &v)) {
		it->state = I_DONE;
		it->code = E_VALUE;
		return;
	}
	if (it->set && r->fmt == F_STRING && (!cJSON_IsString(it->value) || strlen(it->value->valuestring) > 64)) {
		it->state = I_DONE;
		it->code = E_VALUE;
		return;
	}
	switch (r->op) {
	case 0x8204:	/* Generic OnOff */
		if (it->set) { m[0] = 0x82; m[1] = 0x02; m[2] = v ? 1 : 0; m[3] = G.tid; it->msglen = 4; }
		else { m[0] = 0x82; m[1] = 0x01; it->msglen = 2; }
		break;
	case 0x824e:	/* Light Lightness */
		if (it->set) { m[0] = 0x82; m[1] = 0x4c; m[2] = v; m[3] = v >> 8; m[4] = G.tid; it->msglen = 5; }
		else { m[0] = 0x82; m[1] = 0x4b; it->msglen = 2; }
		break;
	case 0x8266:	/* Light CTL Temperature */
		if (it->set) { m[0] = 0x82; m[1] = 0x64; m[2] = v; m[3] = v >> 8; m[4] = 0; m[5] = 0; m[6] = G.tid; it->msglen = 7; }
		else { m[0] = 0x82; m[1] = 0x61; it->msglen = 2; }
		break;
	case 0xc5:	/* Xiaomi vendor model (company 0x038F) */
		m[1] = 0x8f;
		m[2] = 0x03;
		m[3] = (uint8_t)it->siid;
		m[4] = (uint8_t)it->piid;
		if (it->set) {
			m[0] = 0xc3;
			if (r->fmt == F_STRING) {
				size_t n = strlen(it->value->valuestring);
				if (n < 4) n = 4;
				memset(m + 5, 0, n);
				memcpy(m + 5, it->value->valuestring, strlen(it->value->valuestring));
				m[5 + n] = G.tid;
				m[6 + n] = 3;
				it->msglen = 7 + n;
			} else if (r->fmt == F_U64 || r->fmt == F_I64) {
				uint8_t b[8];
				size_t n = 0;
				if (value_wide(r->fmt, it->value, b, &n)) { it->state = I_DONE; it->code = E_VALUE; return; }
				memcpy(m + 5, b, n);
				m[5 + n] = G.tid;
				m[6 + n] = 0;
				it->msglen = 7 + n;
			} else {
				m[5] = v; m[6] = v >> 8; m[7] = v >> 16; m[8] = v >> 24;
				m[9] = G.tid;
				m[10] = r->fmt == F_BOOL ? 1 : r->fmt == F_FLOAT ? 2 : 0;
				it->msglen = 11;
			}
		} else {
			m[0] = 0xc1;
			it->msglen = 5;
		}
		break;
	default:
		it->state = I_DONE;
		it->code = E_NOPROP;
		return;
	}
	if (it->set) G.tid++;
	it->state = I_ACTIVE;
	it->tries = 0;
	it->next_tx = now_ms();
}

static void advance(struct item *it)
{
	if (it->state == I_DEV) {
		if (!mesh_have_keys()) { it->state = I_DONE; it->code = E_NODEV; return; }
		struct dev *d = dev_by_did(it->did);
		if (!d || (d->state == L_FAILED && time(NULL) >= d->retry)) {
			if (!d && !(d = dev_slot())) { it->state = I_DONE; it->code = E_NODEV; return; }
			dev_lookup(d, it->did, 0);
		}
		if (d->state == L_LOADING) return;
		if (d->state != L_OK) { it->state = I_DONE; it->code = E_NODEV; return; }
		it->d = d;
		it->state = I_RULES;
	}
	if (it->state == I_RULES) {
		prod_need(it->d->pdid);
		struct prod *p = prod_get(it->d->pdid, 0);
		if (p && p->state == L_LOADING) return;
		if (!p || p->state != L_OK) { it->state = I_DONE; it->code = E_NOPROP; return; }
		for (int i = 0; i < p->n && !it->r; i++)
			if (p->r[i].siid == it->siid && p->r[i].piid == it->piid) it->r = &p->r[i];
		if (!it->r) { it->state = I_DONE; it->code = E_NOPROP; return; }
		build_msg(it);
	}
}

static void req_reply(struct req *q)
{
	cJSON *m = cJSON_CreateObject(), *res = cJSON_CreateArray();
	cJSON_AddItemToObject(m, "id", q->id);
	q->id = NULL;
	for (int i = 0; i < q->n; i++) {
		struct item *it = &q->it[i];
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "did", it->did);
		cJSON_AddNumberToObject(x, "siid", it->siid);
		cJSON_AddNumberToObject(x, "piid", it->piid);
		int code = it->state == I_DONE ? it->code : E_TIMEOUT;
		cJSON_AddNumberToObject(x, "code", code);
		char *vs = cJSON_PrintUnformatted(it->value);
		fprintf(stderr, "blegw: %s %04x %d.%d%s%s -> %d (%lld ms, %d tx)\n", it->set ? "set" : "get",
			it->d ? it->dst : 0, it->siid, it->piid, vs ? " " : "", vs ? vs : "", code,
			now_ms() - q->start, it->tries);
		free(vs);
		if (!it->set && it->state == I_DONE && !it->code && it->value) {
			cJSON_AddItemToObject(x, "value", it->value);
			it->value = NULL;
		}
		cJSON_AddItemToArray(res, x);
	}
	cJSON_AddItemToObject(m, "result", res);
	bus_send(m);
	cJSON_Delete(m);
}

static void req_free(struct req *q)
{
	for (int i = 0; i < q->n; i++) cJSON_Delete(q->it[i].value);
	cJSON_Delete(q->id);
	free(q);
}

static void advance_all(void)
{
	for (struct req **pp = &G.reqs; *pp;) {
		struct req *q = *pp;
		int open = 0;
		for (int i = 0; i < q->n; i++) {
			advance(&q->it[i]);
			open += q->it[i].state != I_DONE;
		}
		if (!open || now_ms() >= q->deadline) {
			req_reply(q);
			*pp = q->next;
			req_free(q);
		} else {
			pp = &q->next;
		}
	}
	advance_actions();
}

static void on_props(const cJSON *id, int set, const cJSON *params)
{
	struct req *q = calloc(1, sizeof *q);
	if (!q) return;
	q->id = cJSON_Duplicate(id, 1);
	q->set = set;
	q->start = now_ms();
	q->deadline = q->start + REQ_TIMEOUT_MS;
	const cJSON *x;
	cJSON_ArrayForEach(x, params) {
		if (q->n == MAX_ITEMS) break;
		struct item *it = &q->it[q->n++];
		const cJSON *did = cJSON_GetObjectItem(x, "did");
		if (cJSON_IsString(did)) snprintf(it->did, sizeof it->did, "%s", did->valuestring);
		else if (cJSON_IsNumber(did)) snprintf(it->did, sizeof it->did, "%.0f", did->valuedouble);
		it->siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid"));
		it->piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid"));
		it->set = set;
		/* A beacon reports passively. Never truncate a spec PIID to a
		 * Mesh opcode or attempt a Mesh device lookup for a sensor. */
		if (it->piid > 255) {
			if (!set && it->piid >= 1000 && it->piid <= 1511)
				it->value = beacon_property(it->did, it->siid, it->piid);
			it->code = it->value ? 0 : E_NOPROP;
			it->state = I_DONE;
			continue;
		}
		if (set) it->value = cJSON_Duplicate(cJSON_GetObjectItem(x, "value"), 1);
		it->state = I_DEV;
	}
	/* a newer set of the same property wins: older ones stop retransmitting their (stale) value */
	for (int i = 0; set && i < q->n; i++)
		for (struct req *o = G.reqs; o; o = o->next)
			for (int k = 0; k < o->n; k++) {
				struct item *x = &o->it[k];
				if (x->set && x->state != I_DONE && x->siid == q->it[i].siid && x->piid == q->it[i].piid &&
				    !strcmp(x->did, q->it[i].did)) {
					x->state = I_DONE;
					x->code = E_SUPERSEDED;
				}
			}
	q->next = G.reqs;
	G.reqs = q;
#ifdef LX06_TEST_TRACE
	fprintf(stderr, "gateway queue count=%d set=%d first=%d\n", q->n, set, q->n ? q->it[0].state : -1);
#endif
	advance_all();
}

/* Mesh actions are separate from property requests: their reply is an object and their ack carries siid/aiid/tid. */
static void action_reply(struct action_req *a)
{
	cJSON *m = cJSON_CreateObject(), *res;
	cJSON_AddItemToObject(m, "id", a->id);
	a->id = NULL;
	res = cJSON_AddObjectToObject(m, "result");
	int code = a->state == A_DONE ? a->code : E_TIMEOUT;
	cJSON_AddNumberToObject(res, "code", code);
	cJSON_AddArrayToObject(res, "out");
	fprintf(stderr, "blegw: action %04x %d.%d -> %d (%lld ms, %d tx)\n", a->d ? a->dst : 0, a->siid, a->aiid,
		code, now_ms() - a->start, a->tries);
	bus_send(m);
	cJSON_Delete(m);
}

static void action_error(const cJSON *id, int code)
{
	cJSON *m = cJSON_CreateObject(), *res;
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(id, 1));
	res = cJSON_AddObjectToObject(m, "result");
	cJSON_AddNumberToObject(res, "code", code);
	cJSON_AddArrayToObject(res, "out");
	bus_send(m);
	cJSON_Delete(m);
}

/* the CA payload; 0 or a MIoT error code */
static int action_encode(const struct prod *p, int siid, int aiid, uint8_t tid, const cJSON *in, uint8_t *msg,
			 size_t *msglen)
{
	uint8_t *b = msg + 3;
	size_t len = 3;
	int n = 0;
	msg[0] = 0xca;
	msg[1] = 0x8f;
	msg[2] = 0x03;
	b[0] = (uint8_t)siid;
	b[1] = (uint8_t)aiid;
	b[2] = tid;
	memset(b + 3, 0, 5);
	const cJSON *x;
	cJSON_ArrayForEach(x, in) {
		const cJSON *piid = cJSON_GetObjectItem(x, "piid"), *v = cJSON_GetObjectItem(x, "value");
		if (!cJSON_IsObject(x) || !cJSON_IsNumber(piid) || !v) return E_PARAM;
		const struct rule *r = NULL;
		for (int i = 0; p && i < p->n && !r; i++)
			if (p->r[i].siid == siid && p->r[i].piid == (int)piid->valuedouble) r = &p->r[i];
		if (!r) return E_PARAM;
		size_t size = r->fmt == F_BOOL || r->fmt == F_U8 || r->fmt == F_I8 ? 1 :
			      r->fmt == F_U16 || r->fmt == F_I16 ? 2 :
			      r->fmt == F_U32 || r->fmt == F_I32 || r->fmt == F_FLOAT ? 4 : 0;
		uint32_t raw;
		if (!size || value_raw(r->fmt, v, &raw)) return E_VALUE;
		if (len + 1 + size > 8) return E_PARAM;
		b[len] = (uint8_t)piid->valuedouble;
		for (size_t k = 0; k < size; k++) b[len + 1 + k] = (uint8_t)(raw >> (8 * k));
		len += 1 + size;
		n++;
	}
	if (n == 1) len = 8;	/* as the stock plugin */
	*msglen = 3 + len;
	return 0;
}

static void advance_action(struct action_req *a)
{
	if (a->state == A_RULES) goto rules;
	if (a->state != A_DEV) return;
	if (!mesh_have_keys()) { a->state = A_DONE; a->code = E_NODEV; return; }
	struct dev *d = dev_by_did(a->did);
	if (!d || (d->state == L_FAILED && time(NULL) >= d->retry)) {
		if (!d && !(d = dev_slot())) { a->state = A_DONE; a->code = E_NODEV; return; }
		dev_lookup(d, a->did, 0);
	}
	if (d->state == L_LOADING) return;
	if (d->state != L_OK) { a->state = A_DONE; a->code = E_NODEV; return; }
	a->d = d;
	a->state = A_RULES;
rules:;
	const struct prod *p = NULL;
	if (cJSON_GetArraySize(a->in)) {	/* argument widths come from the product's format rules */
		prod_need(a->d->pdid);
		struct prod *pp = prod_get(a->d->pdid, 0);
		if (pp && pp->state == L_LOADING) return;
		if (!pp || pp->state != L_OK) { a->state = A_DONE; a->code = E_NOPROP; return; }
		p = pp;
	}
	a->dst = a->d->addr;
	int code = action_encode(p, a->siid, a->aiid, G.tid, a->in, a->msg, &a->msglen);
	if (code) { a->state = A_DONE; a->code = code; return; }
	G.tid++;
	a->state = A_ACTIVE;
	a->tries = 0;
	a->next_tx = now_ms();
}

static void advance_actions(void)
{
	for (struct action_req **pp = &G.actions; *pp;) {
		struct action_req *a = *pp;
		advance_action(a);
		if (a->state == A_DONE || now_ms() >= a->deadline) {
			action_reply(a);
			*pp = a->next;
			cJSON_Delete(a->id);
			cJSON_Delete(a->in);
			free(a);
		} else {
			pp = &a->next;
		}
	}
}

static void on_action(const cJSON *id, const cJSON *params)
{
	int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "siid"));
	int aiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "aiid"));
	const cJSON *in = cJSON_GetObjectItem(params, "in"), *did = cJSON_GetObjectItem(params, "did");
	if (!G.enabled) { action_error(id, E_NODEV); return; }
	if (cJSON_IsString(did) && !strncmp(did->valuestring, "group.", 6)) { action_error(id, E_UNSUPPORTED); return; }
	if (siid < 1 || siid > 255 || aiid < 1 || aiid > 255 || (in && !cJSON_IsArray(in)) || cJSON_GetArraySize(in) > 7) {
		action_error(id, E_PARAM);
		return;
	}
	struct action_req *a = calloc(1, sizeof *a);
	if (!a) { action_error(id, E_NODEV); return; }
	a->id = cJSON_Duplicate(id, 1);
	if (cJSON_IsString(did)) snprintf(a->did, sizeof a->did, "%s", did->valuestring);
	else if (cJSON_IsNumber(did)) snprintf(a->did, sizeof a->did, "%.0f", did->valuedouble);
	if (!a->did[0]) { cJSON_Delete(a->id); free(a); action_error(id, E_PARAM); return; }
	a->siid = siid;
	a->aiid = aiid;
	a->in = in ? cJSON_Duplicate(in, 1) : NULL;
	a->state = A_DEV;
	a->start = now_ms();
	a->deadline = a->start + REQ_TIMEOUT_MS;
	a->next = G.actions;
	G.actions = a;
	advance_all();
}

/* Does (command, tries, since) go before the best so far? Commands before reads, then whoever was aired least. */
static int tx_before(int command, int tries, long long since, int *b_command, int *b_tries, long long *b_since)
{
	if (*b_tries >= 0) {
		if (command != *b_command) { if (!command) return 0; }
		else if (tries != *b_tries) { if (tries > *b_tries) return 0; }
		else if (since >= *b_since) return 0;
	}
	*b_command = command;
	*b_tries = tries;
	*b_since = since;
	return 1;
}

/* Air one message, if the radio is free; what waits stays here, so that it can still be overtaken, answered or
 * superseded. A try is a message that was aired. Returns ms until it has to run again, -1: mesh_tick knows. */
static int tx_due(void)
{
	long long t = now_ms(), next = -1, b_since = 0;
	int expired = 0, b_command = 0, b_tries = -1;
	for (struct req *q = G.reqs; q; q = q->next) {
		if (t >= q->deadline) expired = 1;
		for (int i = 0; i < q->n; i++) {
			struct item *it = &q->it[i];
			if (it->state != I_ACTIVE || it->tries < TX_TRIES || t < it->next_tx) continue;
			it->state = I_DONE;
			it->code = E_TIMEOUT;
			expired = 1;
		}
	}
	for (struct action_req *a = G.actions; a; a = a->next) {
		if (t >= a->deadline) expired = 1;
		if (a->state != A_ACTIVE || a->tries < TX_TRIES || t < a->next_tx) continue;
		a->state = A_DONE;
		a->code = E_TIMEOUT;
		expired = 1;
	}
	if (expired) advance_all();

	int idle = !G.bind.connecting && mesh_idle();
	struct item *item = NULL;
	struct action_req *action = NULL;
	for (struct req *q = G.reqs; q; q = q->next) {
		if (next < 0 || q->deadline < next) next = q->deadline;
		for (int i = 0; i < q->n; i++) {
			struct item *it = &q->it[i];
			if (it->state != I_ACTIVE) continue;
			if (t < it->next_tx || it->tries >= TX_TRIES) {
				if (it->next_tx < next) next = it->next_tx;
			} else if (idle && tx_before(it->set, it->tries, it->next_tx, &b_command, &b_tries, &b_since)) {
				item = it;
			}
		}
	}
	for (struct action_req *a = G.actions; a; a = a->next) {
		if (next < 0 || a->deadline < next) next = a->deadline;
		if (a->state != A_ACTIVE) continue;
		if (t < a->next_tx || a->tries >= TX_TRIES) {
			if (a->next_tx < next) next = a->next_tx;
		} else if (idle && tx_before(1, a->tries, a->next_tx, &b_command, &b_tries, &b_since)) {
			action = a;
			item = NULL;
		}
	}
	if (action) {
		int sent = !dev_send(action->d, action->dst, action->msg, action->msglen);
		/* devices forget the tid after 6 s: a late copy would be carried out once more */
		if (sent && !action->tries && t + ACTION_AIR_MS < action->deadline) action->deadline = t + ACTION_AIR_MS;
		action->tries += sent;
		action->next_tx = t + (sent ? TX_RETRY_MS : TX_BUSY_MS);
		return 0;
	}
	if (item) {
		int sent = !dev_send(item->d, item->dst, item->msg, item->msglen);
		for (struct req *q = G.reqs; q; q = q->next)	/* one question answers everybody who asks the same */
			for (int i = 0; i < q->n; i++) {
				struct item *it = &q->it[i];
				if (it != item && (it->state != I_ACTIVE || it->set || item->set || it->d != item->d || it->dst != item->dst ||
						   it->msglen != item->msglen || memcmp(it->msg, item->msg, it->msglen)))
					continue;
				it->tries += sent;
				it->next_tx = t + (sent ? TX_RETRY_MS : TX_BUSY_MS);
			}
		return 0;
	}
	return next < 0 ? -1 : (int)(next - t > 0 ? next - t : 0);
}

/* ---- incoming mesh status ---- */

/* `answer`: somebody here asked for it, and gets it. It is news to the others only if it is not what was known:
 * a switch may be pressed while it is being read. */
static void report(struct dev *d, int elem, int siid, int piid, cJSON *v, int answer)
{
	static struct seen { char did[40]; int elem, siid, piid; char val[32]; long long t; } last[64];
	char *vs = cJSON_PrintUnformatted(v), val[32];
	long long t = now_ms();
	snprintf(val, sizeof val, "%s", vs ? vs : "");
	struct seen *l = &last[0];
	for (int i = 0; i < 64; i++) {
		if (!strcmp(last[i].did, d->did) && last[i].elem == elem && last[i].siid == siid && last[i].piid == piid) {
			l = &last[i];
			break;
		}
		if (last[i].t < l->t) l = &last[i];
	}
	int known = !strcmp(l->did, d->did) && l->elem == elem && l->siid == siid && l->piid == piid;
	int same = known && !strcmp(l->val, val);
	/* devices repeat their publications: once is enough */
	int silent = answer ? !known || same : same && t - l->t < 3000;
	if (!silent || !known) {
		snprintf(l->did, sizeof l->did, "%s", d->did);
		l->elem = elem;
		l->siid = siid;
		l->piid = piid;
		snprintf(l->val, sizeof l->val, "%s", val);
		l->t = silent ? t - 3000 : t;	/* not reported yet */
	}
	if (silent) {
		if (answer && known) l->t = t;	/* a second answer to the same question is no publication */
		free(vs);
		cJSON_Delete(v);
		return;
	}
	fprintf(stderr, "blegw: %04x %d.%d = %s\n", d->addr + elem, siid, piid, vs ? vs : "?");
	free(vs);
	cJSON *m = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(m, "params"), *x = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "properties_changed");
	cJSON_AddStringToObject(x, "did", d->did);
	cJSON_AddNumberToObject(x, "siid", siid);
	cJSON_AddNumberToObject(x, "piid", piid);
	cJSON_AddItemToObject(x, "value", v);
	cJSON_AddItemToArray(a, x);
	gw_send(m);
}

/* a status for (siid, piid) of d: completes waiting items, otherwise reported */
static void status_bytes(struct dev *d, uint16_t src, int siid, int piid, const uint8_t *raw, size_t n, int type)
{
	int elem = src - d->addr;
	const struct rule *r = NULL;
	struct prod *p = prod_get(d->pdid, 0);
	for (int i = 0; p && i < p->n && !r; i++)
		if (p->r[i].siid == siid && p->r[i].piid == piid && p->r[i].index == elem) r = &p->r[i];
	int fmt = r ? r->fmt : F_OTHER, waited = 0;
	if (fmt == F_STRING && n >= 3 && raw[n - 1] == 3) n -= 2;	/* trailing tid + string type */
	cJSON *val = value_json_bytes(fmt, raw, n, type);
	if (!val) return;
	for (struct req *q = G.reqs; q; q = q->next)
		for (int i = 0; i < q->n; i++) {
			struct item *it = &q->it[i];
			if (it->state != I_ACTIVE || it->d != d || it->dst != src || it->siid != siid || it->piid != piid) continue;
			/* a switch reporting the old state is not the answer to this set; numbers may come back clamped */
			if (it->set && fmt == F_BOOL && cJSON_IsBool(it->value) && cJSON_IsBool(val) &&
			    cJSON_IsTrue(it->value) != cJSON_IsTrue(val))
				continue;
			it->state = I_DONE;
			it->code = 0;
			if (!it->set) it->value = cJSON_Duplicate(val, 1);
			waited = 1;
		}
	report(d, elem, siid, piid, val, waited);
	if (waited) advance_all();
}

/* a SIG model status: the property is the rule with that status opcode */
static void sig_status(struct dev *d, uint16_t src, unsigned op, uint32_t raw, size_t raw_n)
{
	int elem = src - d->addr;
	struct prod *p = prod_get(d->pdid, 0);
	uint8_t b[4] = { (uint8_t)raw, (uint8_t)(raw >> 8), (uint8_t)(raw >> 16), (uint8_t)(raw >> 24) };
	for (int i = 0; p && i < p->n; i++)
		if (p->r[i].op == op && p->r[i].index == elem) {
			status_bytes(d, src, p->r[i].siid, p->r[i].piid, b, raw_n > 4 ? 4 : raw_n, 0);
			return;
		}
}

static void action_ack(uint16_t src, const uint8_t *p, size_t len)
{
	int matched = 0;
	for (struct action_req *a = G.actions; a; a = a->next) {
		if (a->state != A_ACTIVE || a->dst != src || len < 3 || a->msg[3] != p[0] || a->msg[4] != p[1] ||
		    a->msg[5] != p[2])
			continue;
		a->state = A_DONE;
		a->code = 0;
		matched = 1;
	}
	if (matched) advance_all();
}

static void on_access(void *ctx, const struct mesh_rx *m)
{
	(void)ctx;
	if (!m->akf || !G.enabled) return;
	struct dev *d = dev_by_addr(m->src);
	if (!d || (d->state == L_FAILED && time(NULL) >= d->retry)) {
		if (!G.cloud || !m->src || m->src >= 0x8000) return;
		if (!d && !(d = dev_slot())) return;
		dev_lookup(d, NULL, m->src);
	}
	/* Keep the first observation while query_dev resolves the address. */
	if (d->state != L_OK && d->state != L_LOADING) return;
	d->seen = time(NULL);
	d->rssi = m->rssi;
	d->ttl = m->ttl;
	d->heard = 1;
	if (d->state != L_OK) return;
	const uint8_t *p = m->params;
	/* Optional transition fields describe the target, not the current value. */
	if (m->opcode == 0x8204 && (m->len == 1 || m->len == 3) && p[0] <= 1)
		sig_status(d, m->src, m->opcode, p[0], 1);
	else if ((m->opcode == 0x824e && (m->len == 2 || m->len == 5)) ||
		 (m->opcode == 0x8266 && (m->len == 4 || m->len == 9)))
		sig_status(d, m->src, m->opcode, (uint32_t)(p[0] | p[1] << 8), 2);
	else if (m->opcode == 0xcb8f03 && m->len >= 3) action_ack(m->src, p, m->len);
	else if ((m->opcode == 0xc58f03 || m->opcode == 0xce8f03) && m->len >= 3) {
		if (m->len >= 8 && p[m->len - 1] <= 3)	/* [siid][piid][value][tid][type] */
			status_bytes(d, m->src, p[0], p[1], p + 2, m->len - 4, p[m->len - 1]);
		else if (m->len <= 6)	/* [siid][piid][value 1..4] */
			status_bytes(d, m->src, p[0], p[1], p + 2, m->len - 2, -1);
	}
}

static void on_other_adv(void *ctx, const struct hci_adv *a)
{
	if (G.enabled) beacon_on_adv(ctx, a);
}

static void on_beacon(void *ctx, int flags, uint32_t iv)
{
	(void)ctx;
	static int last_kr = -1;
	if (flags & 1 && last_kr != 1) {
		last_kr = 1;
		G.keys_fresh = 0;
		G.keys_retry = now_ms();
	} else if (!(flags & 1)) {
		last_kr = 0;
	}
	if (iv != mesh_iv() || mesh_iv_update())
		fprintf(stderr, "blegw: authenticated beacon IV %u update=%d key_refresh=%d\n", iv, mesh_iv_update(),
			mesh_key_refresh());
}

/* ---- keys and keepalive ---- */

static void key_list_done(cJSON *res, cJSON *err, intptr_t arg);

static void key_request_cb(int stage, int offset)
{
	cJSON *q = cJSON_CreateObject();
	cJSON_AddNumberToObject(q, "offset", offset);
	cJSON_AddNumberToObject(q, "limit", 10);
	cloud_call(stage == 1 ? "_sync.ble_mesh_ctl_netkey_get" : "_sync.ble_mesh_ctl_appkey_get", q,
		   key_list_done, G.session, 0);
}

static void key_finish(void)
{
	if (!G.key_doc) return;
	if (!mesh_set_keys(G.key_doc)) {
		cJSON *root = cJSON_GetObjectItem(G.key_doc, "result");
		if (!cJSON_HasObjectItem(root, "uni_address")) cJSON_AddNumberToObject(root, "uni_address", mesh_own_addr());
		write_json(G.o->keys, G.key_doc);
		G.keys_fresh = 1;
		int nn = 0, na = 0;
		mesh_key_counts(&nn, &na);
		fprintf(stderr, "blegw: mesh keys from the cloud (%d net, %d app, IV index %u, addr %04x)\n",
			nn, na, mesh_iv(), mesh_own_addr());
		advance_all();
	} else {
		fprintf(stderr, "blegw: no mesh keys from the cloud%s\n", mesh_have_keys() ? ", using the cached ones" : "");
		G.keys_retry = now_ms() + 60000;
	}
	cJSON_Delete(G.key_doc);
	G.key_doc = NULL;
}

static void key_list_done(cJSON *res, cJSON *err, intptr_t arg)
{
	if (!G.cloud || (uint32_t)arg != G.session) return;
	if (!res || err || !G.key_doc) {
		if (!res) fprintf(stderr, "blegw: mesh key list fetch failed, using ctl pair\n");
		key_finish();
		return;
	}
	const char *field = G.key_stage == 1 ? "netkey_list" : "appkey_list";
	const cJSON *list = cJSON_GetObjectItem(res, field);
	int got = cJSON_GetArraySize(list);
	cJSON *root = cJSON_GetObjectItem(G.key_doc, "result");
	cJSON *dst = cJSON_GetObjectItem(root, field);
	if (!dst) dst = cJSON_AddArrayToObject(root, field);
	for (int i = 0; i < got; i++) cJSON_AddItemToArray(dst, cJSON_Duplicate(cJSON_GetArrayItem(list, i), 1));
	if (got >= 10 && ++G.key_pages < 8) {
		key_request_cb(G.key_stage, got * G.key_pages);
		return;
	}
	if (G.key_stage == 1) {
		G.key_stage = 2;
		G.key_pages = 0;
		key_request_cb(2, 0);
		return;
	}
	key_finish();
}

static void keys_done(cJSON *res, cJSON *err, intptr_t arg)
{
	if (!G.cloud || (uint32_t)arg != G.session) return;
	if (!res || err) {
		fprintf(stderr, "blegw: no mesh keys from the cloud%s\n", mesh_have_keys() ? ", using the cached ones" : "");
		G.keys_retry = now_ms() + 60000;
		return;
	}
	cJSON_Delete(G.key_doc);
	G.key_doc = cJSON_CreateObject();
	if (!G.key_doc) return;
	cJSON_AddItemToObject(G.key_doc, "result", cJSON_Duplicate(res, 1));
	G.key_stage = 1;
	G.key_pages = 0;
	key_request_cb(1, 0);
}

static void keys_fetch(void)
{
	cJSON *q = cJSON_CreateObject();
	struct timespec up;
	clock_gettime(CLOCK_BOOTTIME, &up);
	cJSON_AddStringToObject(q, "did", G.gw_did);
	cJSON_AddNumberToObject(q, "uni_address", mesh_own_addr());
	cJSON_AddNumberToObject(q, "life", (double)up.tv_sec);
	cJSON_AddStringToObject(q, "cm_version", "4.1.4_0000");
	cJSON_AddStringToObject(q, "cm_commit_id", "stable-4.1/V4.1.4-0-gc822f298/2025-09-11-15:28:38");
	G.keys_retry = now_ms() + 60000;
	cloud_call("_sync.ble_mesh_ctl_info", q, keys_done, G.session, 0);
}

static void ka_done(cJSON *res, cJSON *err, intptr_t arg)
{
	const cJSON *code = cJSON_GetObjectItem(res, "code");
	int ok = res && !err && !cJSON_IsNull(res) && !cJSON_IsFalse(res) && !(cJSON_IsNumber(code) && code->valueint);
	const cJSON *iv = cJSON_GetObjectItem(res, "report_interval");
	long long now = now_ms();
	int matched = 0;
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		if (d->ka_batch != (uint32_t)arg) continue;
		matched = 1;
		d->ka_batch = 0;
		if (ok) {
			if (cJSON_IsNumber(iv) && iv->valueint >= 60 && iv->valueint <= 86400) G.ka_interval = iv->valueint;
			d->reported = 1;
			d->ka_due = now + G.ka_interval * 1000LL;
			/* A packet received during the call still needs the next report. */
		} else {
			d->heard = 1;
			d->ka_due = now + KA_RETRY_MS;
		}
	}
	if (!ok && !err) err = res;
	if (matched) upload_done(res, err, (intptr_t)strdup("_sync.ble_mesh_keep_alive"));
}

static void keepalive(void)
{
	if (!gw_online() || !G.keys_fresh) return;
	long long now = now_ms();
	cJSON *a = NULL;
	int type = 0, count = 0;
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		if (d->state != L_OK || !d->heard || d->ka_batch || now < d->ka_due) continue;
		int uptype = d->reported ? 2 : 1;
		if (!a) {
			a = cJSON_CreateArray();
			if (!a) return;
			type = uptype;
			G.ka_batch++;
			if (!G.ka_batch) G.ka_batch++; /* zero means no pending call */
		}
		if (type != uptype) continue;
		cJSON *x = cJSON_CreateObject();
		if (!x) break;
		cJSON_AddStringToObject(x, "did", d->did);
		cJSON_AddNumberToObject(x, "rssi", d->rssi);
		cJSON_AddNumberToObject(x, "hops", d->ttl >= 7 ? 0 : 7 - d->ttl);
		cJSON_AddNumberToObject(x, "ts", (double)d->seen);
		cJSON_AddItemToArray(a, x);
		d->ka_batch = G.ka_batch;
		d->heard = 0;
		fprintf(stderr, "blegw: keepalive %04x rssi %d hops %d uptype %d\n", d->addr, d->rssi,
			d->ttl >= 7 ? 0 : 7 - d->ttl, type);
		if (++count == KA_BATCH) break;
	}
	if (count) cloud_call("_sync.ble_mesh_keep_alive", a, ka_done, G.ka_batch, type);
	else cJSON_Delete(a);
}

/* ---- bus messages ---- */

/* OOBE restarts miot, but the gateway can survive the whole rebind. Both a new
 * bus connection and an in-place cloud login must start a fresh ctl_info sync. */
static void cloud_state(int online)
{
	if (G.cloud == online) return;
	G.cloud = online;
	G.keys_fresh = 0;
	G.keys_retry = 0;
	cJSON_Delete(G.key_doc);
	G.key_doc = NULL;
	if (!online) return;
	G.session++;
	time_t now = time(NULL);
	for (int i = 0; i < G.ndev; i++) {
		struct dev *d = &G.dev[i];
		d->ka_batch = 0;
		d->ka_due = 0;
		d->reported = 0;
		d->heard = d->seen && now >= d->seen && now - d->seen <= G.ka_interval;
	}
	G.ka_interval = KA_DEFAULT_S;
}

static void status_done(cJSON *res, cJSON *err, intptr_t arg)
{
	(void)err;
	(void)arg;
	const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(res, "did"));
	const char *cl = cJSON_GetStringValue(cJSON_GetObjectItem(res, "cloud"));
	if (did) snprintf(G.gw_did, sizeof G.gw_did, "%s", did);
	cloud_state(cl && !strcmp(cl, "online"));
}

static const char *scan_name(unsigned pid)
{
	const struct prod *p = prod_get(pid, 0);
	return p ? p->name : "";
}

static void gateway_adv(void *ctx, const struct hci_adv *a)
{
	if (G.scan.deadline && G.enabled) discovery_receive(&G.scan, a, now_ms());
	if (G.probe.until && G.enabled) {
		struct pb_link *l = &G.probe.link;
		long long now = now_ms();
		for (size_t off = 0; off < a->len;) {
			size_t len = a->data[off] + 1u;
			if (len == 1 || len > a->len - off) break;
			int n = pb_receive(l, a->data + off, len, now);
			off += len;
			if (n) {
				/* The diagnostic ends before Provisioning Start or any key exchange. */
				if (G.probe.invited && n == 12 && l->rx[0] == 1 && l->rx[1]) {
					memcpy(G.probe.caps, l->rx, 12);
					G.probe.complete = 1;
				}
				pb_close(l, 2, now);
			}
		}
	}
	mesh_on_adv(ctx, a);
}

static int probe_tick(void)
{
	if (!G.probe.until) return -1;
	struct pb_link *l = &G.probe.link;
	long long now = now_ms();
	if (!G.enabled || now >= G.probe.until) pb_close(l, 1, now);
	if (l->state == PB_OPEN && !G.probe.invited)
		G.probe.invited = !pb_send(l, (uint8_t[]){0,0}, 2, now);
	int t = mesh_pb_tick(l, now);
	if (l->state != PB_DONE && now < G.probe.until + 2000) return t;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", G.probe.id);
	if (G.probe.complete) {
		const uint8_t *p = G.probe.caps;
		cJSON *r = cJSON_AddObjectToObject(m, "result");
		cJSON_AddNumberToObject(r, "elements", p[1]);
		cJSON_AddNumberToObject(r, "algorithms", p[2] << 8 | p[3]);
		cJSON_AddNumberToObject(r, "public_key", p[4]);
		cJSON_AddNumberToObject(r, "static_oob", p[5]);
		cJSON_AddNumberToObject(r, "output_size", p[6]);
		cJSON_AddNumberToObject(r, "output_actions", p[7] << 8 | p[8]);
		cJSON_AddNumberToObject(r, "input_size", p[9]);
		cJSON_AddNumberToObject(r, "input_actions", p[10] << 8 | p[11]);
	} else {
		cJSON *e = cJSON_AddObjectToObject(m, "error");
		cJSON_AddNumberToObject(e, "code", -32002);
		cJSON_AddStringToObject(e, "message", "no provisioning capabilities");
	}
	if (G.probe.id) bus_send(m);
	cJSON_Delete(m);
	memset(&G.probe, 0, sizeof G.probe);
	return t;
}

static int scan_tick(void)
{
	if (!G.scan.deadline) return -1;
	long long left = G.scan.deadline - now_ms();
	if (G.enabled && left > 0) return (int)left;
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "id", G.scan.id);
	cJSON_AddStringToObject(r, "method", "_local.miot_device_scan_result");
	if (!G.enabled) G.scan.count = 0;
	cJSON_AddItemToObject(r, "params", discovery_result(&G.scan, scan_name));
	bus_send(r);
	cJSON_Delete(r);
	G.scan.deadline = 0;
	G.scan.valid_until = now_ms() + 60000;
	return -1;
}

/* ---- adding devices (prov.c) ---- */

/* Linux sockaddr_l2 (no BlueZ headers in the toolchain) */
struct l2_addr { sa_family_t family; uint16_t psm; uint8_t addr[6]; uint16_t cid; uint8_t type; };

/* Pause before the kernel connects. Resume only after the link is gone, and always rewrite the scan state:
 * the kernel turns its own connection scan off when the link comes up, which also stops ours. */
static void bind_scan(int on)
{
	if (on && !G.bind.scan_paused) return;
	if (hci_scan(G.h, on, 60) && on) fprintf(stderr, "blegw: cannot resume scanning\n");
	G.bind.scan_paused = !on;
}

static void bind_close(void *ctx)
{
	(void)ctx;
	if (G.bind.fd >= 0) close(G.bind.fd);
	G.bind.fd = -1;
	G.bind.connecting = 0;
	bind_scan(1);
}

static int bind_att(void *ctx, const uint8_t *pdu, size_t len)
{
	(void)ctx;
	return G.bind.fd >= 0 && send(G.bind.fd, pdu, len, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

static void bind_cloud_done(cJSON *res, cJSON *err, intptr_t gen)
{
	if (!G.bind.active || gen != G.bind.gen) return;
	if (err || !res) {	/* error objects carry only a code and a message */
		char *e = err ? cJSON_PrintUnformatted(err) : NULL;
		fprintf(stderr, "blegw: provisioning cloud step %d: %s\n", G.bind.p.state, e ? e : "no answer");
		free(e);
	}
	prov_cloud(&G.bind.p, res, err, now_ms());
}

static void bind_cloud(void *ctx, const char *method, cJSON *params)
{
	(void)ctx;
	cloud_call(method, params, bind_cloud_done, (intptr_t)G.bind.gen, 0);
}

static void bind_item(cJSON *arr, const struct candidate *c, const char *did, const char *error)
{
	const uint8_t *m = c->mac;
	char uuid[33], mac[18];
	for (int j = 0; j < 16; j++) snprintf(uuid + 2 * j, 3, "%02x", c->uuid[j]);
	snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "friendly_name", scan_name(c->pid));
	cJSON_AddStringToObject(o, "uuid", uuid);
	cJSON_AddNumberToObject(o, "pid", c->pid);
	cJSON_AddStringToObject(o, "mac", mac);
	cJSON_AddNumberToObject(o, "rssi", c->rssi);
	if (did) cJSON_AddStringToObject(o, "did", did);
	if (error) cJSON_AddStringToObject(o, "error", error);
	cJSON_AddItemToArray(arr, o);
}

/* connect to the next candidate; 0 when a session started */
static int bind_next(void)
{
	static const struct prov_ops ops = { .att = bind_att, .cloud = bind_cloud, .close = bind_close };
	while (G.bind.next < G.bind.count) {
		const struct candidate *c = &G.bind.list[G.bind.next++];
		struct prov_net net;
		long long now = now_ms();
		const char *why = NULL;
		G.bind.gen++;
		if (!G.enabled) why = "gateway disabled";
		else if (!G.cloud) why = "cloud offline";
		else if (mesh_prov_net(net.key, &net.idx, &net.flags, &net.iv)) why = "no mesh keys";
		if (!why) {
			struct l2_addr local = { .family = AF_BLUETOOTH, .cid = 4, .type = 1 };
			struct l2_addr peer = { .family = AF_BLUETOOTH, .cid = 4, .type = c->addr_type ? 2 : 1 };
			for (int i = 0; i < 6; i++) peer.addr[i] = c->addr[5 - i];
			if (hci_kernel_le(G.o->hci)) fprintf(stderr, "blegw: cannot enable LE in the kernel\n");
			prov_start(&G.bind.p, &ops, c->mac, c->pid, &net, now);
			memset(net.key, 0, sizeof net.key);
			bind_scan(0);
			int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
			if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof local) ||
			    (connect(fd, (struct sockaddr *)&peer, sizeof peer) && errno != EINPROGRESS)) {
				fprintf(stderr, "blegw: LE connect: %s\n", strerror(errno));
				if (fd >= 0) close(fd);
				bind_scan(1);
				why = "cannot connect";
			} else {
				G.bind.fd = fd;
				G.bind.connecting = 1;
				fprintf(stderr, "blegw: provisioning a product %u device (rssi %d)\n", c->pid, c->rssi);
				return 0;
			}
		}
		bind_item(G.bind.failed, c, NULL, why);
	}
	return -1;
}

static void bind_report(void)
{
	cJSON *m = cJSON_CreateObject(), *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(m, "id", (double)G.bind.id);
	cJSON_AddStringToObject(m, "method", "_local.miot_bind_device_result");
	cJSON_AddItemToObject(p, "succeeded", G.bind.succeeded);
	cJSON_AddItemToObject(p, "failed", G.bind.failed);
	G.bind.succeeded = G.bind.failed = NULL;
	if (G.bind.id) bus_send(m);
	cJSON_Delete(m);
	G.bind.active = 0;
	G.bind.gen++;
}

/* one session finished: record it, go on with the next candidate */
static void bind_finished(void)
{
	struct prov *p = &G.bind.p;
	const struct candidate *c = &G.bind.list[G.bind.next - 1];
	bind_close(NULL);
	if (p->ok) {
		fprintf(stderr, "blegw: new mesh device at %04x\n", p->unicast);
		bind_item(G.bind.succeeded, c, p->did, NULL);
		G.keys_fresh = 0;	/* its AppKey may be new to us */
		G.keys_retry = 0;
		struct dev *d = dev_by_did(p->did);
		if (!d) d = dev_slot();
		if (d) dev_lookup(d, p->did, 0);
	} else bind_item(G.bind.failed, c, p->did[0] ? p->did : NULL, p->error ? p->error : "failed");
	OPENSSL_cleanse(p, sizeof *p);
	if (bind_next()) bind_report();
}

static int bind_tick(void)
{
	if (!G.bind.active) return -1;
	long long now = now_ms();
	int t = prov_tick(&G.bind.p, now);
	if (t < 0) { bind_finished(); return G.bind.active ? 0 : -1; }
	return t;
}

static void bind_io(short revents)
{
	long long now = now_ms();
	if (G.bind.connecting) {
		int err = 0;
		socklen_t len = sizeof err;
		if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
		if (getsockopt(G.bind.fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) {
			fprintf(stderr, "blegw: LE connect: %s\n", strerror(err ? err : errno));
			bind_close(NULL);
			prov_disconnected(&G.bind.p, now);
			return;
		}
		G.bind.connecting = 0;
		/* writes block (briefly, LE flow control) instead of dropping RDT frames */
		fcntl(G.bind.fd, F_SETFL, fcntl(G.bind.fd, F_GETFL) & ~O_NONBLOCK);
		struct timeval tv = { .tv_sec = 2 };
		setsockopt(G.bind.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		fprintf(stderr, "blegw: connected\n");
		prov_connected(&G.bind.p, now);
		return;
	}
	uint8_t buf[600];
	ssize_t r = recv(G.bind.fd, buf, sizeof buf, MSG_DONTWAIT);
	if (r > 0) { prov_att(&G.bind.p, buf, (size_t)r, now); return; }
	if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
	fprintf(stderr, "blegw: link closed (%s)\n", r ? strerror(errno) : "eof");
	bind_close(NULL);
	prov_disconnected(&G.bind.p, now);
}

/* _local.miot_bind_device: 0 (accepted, the result follows) or an error code */
static int bind_request(long long id, const cJSON *params)
{
	if (!G.enabled) return E_NODEV;
	if (G.bind.active || G.scan.deadline || G.probe.until) return -32001;
	const cJSON *one = cJSON_GetObjectItem(params, "uuid"), *many = cJSON_GetObjectItem(params, "uuids"), *x;
	long long now = now_ms();
	G.bind.count = 0;
	if (one || many) {
		cJSON *tmp = NULL;
		if (one) { tmp = cJSON_CreateArray(); cJSON_AddItemToArray(tmp, cJSON_Duplicate(one, 1)); many = tmp; }
		cJSON_ArrayForEach(x, many) {
			const struct candidate *c = discovery_find(&G.scan, cJSON_GetStringValue(x), now);
			if (!c || G.bind.count == 10) { cJSON_Delete(tmp); return -32602; }
			G.bind.list[G.bind.count++] = *c;
		}
		cJSON_Delete(tmp);
	} else if (now < G.scan.valid_until) {
		for (int i = 0; i < G.scan.count; i++) G.bind.list[G.bind.count++] = G.scan.nodes[i];
	}
	if (!G.bind.count) return -32602;
	G.bind.id = id;
	G.bind.next = 0;
	G.bind.active = 1;
	G.bind.succeeded = cJSON_CreateArray();
	G.bind.failed = cJSON_CreateArray();
	G.scan.valid_until = 0;	/* candidates are used once */
	return 0;
}

static void bus_msg(cJSON *m)
{
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *id = cJSON_GetObjectItem(m, "id");
	if (!method) {	/* a reply to one of our calls */
		if (!cJSON_IsNumber(id)) return;
		for (struct call **pp = &G.calls; *pp; pp = &(*pp)->next) {
			struct call *c = *pp;
			if (c->id != (long long)id->valuedouble) continue;
			*pp = c->next;
			cJSON *err = cJSON_GetObjectItem(m, "error");
			if (c->cb) c->cb(err ? NULL : cJSON_GetObjectItem(m, "result"), err, c->arg);
			free(c);
			return;
		}
		return;
	}
	cJSON *params = cJSON_GetObjectItem(m, "params");
	if (!strcmp(method, "local.catalog") && cJSON_IsNumber(id)) {
		cJSON *reply = cJSON_CreateObject();
		cJSON_AddItemToObject(reply, "id", cJSON_Duplicate(id, 1));
		cJSON_AddItemToObject(reply, "result", catalog_export());
		bus_send(reply);
		cJSON_Delete(reply);
		return;
	}
	if (!strcmp(method, "local.status")) {
		const char *s = cJSON_GetStringValue(params);
		if (s) cloud_state(!strcmp(s, "cloud_online"));
		return;
	}
	if (!strncmp(method, "local.", 6)) return;	/* volume, night mode: not ours */
	if (!id) return;
	if ((!strcmp(method, "_local.miot_device_scan") || !strcmp(method, "_local.mesh_capabilities")) && cJSON_IsNumber(id)) {
		int err = !G.enabled ? E_NODEV : G.probe.until || G.scan.deadline || G.bind.active ? -32001 : 0;
		if (!err && !strcmp(method, "_local.mesh_capabilities")) {
			long long now = now_ms();
			const char *uuid = cJSON_GetStringValue(cJSON_GetObjectItem(params, "uuid"));
			const struct candidate *c = discovery_find(&G.scan, uuid, now);
			if (c && !pb_open(&G.probe.link, c->uuid, now)) {
				G.probe.until = now + 20000;
				G.probe.id = (long long)id->valuedouble;
				return;
			}
			err = -32602;
		} else if (!err) err = discovery_start(&G.scan, (long long)id->valuedouble, params, now_ms());
		cJSON *r = cJSON_CreateObject();
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		if (err) {
			cJSON *e = cJSON_AddObjectToObject(r, "error");
			cJSON_AddNumberToObject(e, "code", err);
			cJSON_AddStringToObject(e, "message", !G.enabled ? "gateway disabled" :
						err == -32001 ? "scan busy" : "invalid scan options or expired candidate");
		} else cJSON_AddStringToObject(r, "result", "ok");
		bus_send(r);
		cJSON_Delete(r);
		return;
	}
	if (!strcmp(method, "_local.miot_bind_device") && cJSON_IsNumber(id)) {
		int err = bind_request((long long)id->valuedouble, params);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		if (err) {
			cJSON *e = cJSON_AddObjectToObject(r, "error");
			cJSON_AddNumberToObject(e, "code", err);
			cJSON_AddStringToObject(e, "message", err == E_NODEV ? "gateway disabled" : err == -32001 ? "busy" :
						"unknown or expired candidate (scan first)");
		} else cJSON_AddStringToObject(r, "result", "ok");
		bus_send(r);
		cJSON_Delete(r);
		if (!err && bind_next()) bind_report();
		return;
	}
	if (!strncmp(method, "bt_gateway_", 11)) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		if (!strcmp(method, "bt_gateway_status")) {
			cJSON_AddStringToObject(cJSON_AddObjectToObject(r, "result"), "gateway_status",
						G.enabled ? "enable" : "disable");
		} else {
			int on = !strcmp(method, "bt_gateway_enable");
			if (on != G.enabled) {
				G.enabled = on;
				if (!on) G.scan.valid_until = 0;
				FILE *f = fopen(ENABLE_FILE, "w");
				if (f) { fputs(on ? "1\n" : "0\n", f); fclose(f); }
				fprintf(stderr, "blegw: Bluetooth gateway %s\n", on ? "on" : "off");
			}
			cJSON_AddItemToArray(cJSON_AddArrayToObject(r, "result"), cJSON_CreateString("ok"));
		}
		bus_send(r);
		cJSON_Delete(r);
		return;
	}
	if (!G.enabled && (!strcmp(method, "get_properties") || !strcmp(method, "set_properties"))) {
		cJSON *r = cJSON_CreateObject(), *res = cJSON_AddArrayToObject(r, "result"), *x;
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
		cJSON_ArrayForEach(x, params) {
			cJSON *y = cJSON_CreateObject();
			cJSON_AddItemToObject(y, "did", cJSON_Duplicate(cJSON_GetObjectItem(x, "did"), 1));
			cJSON_AddNumberToObject(y, "siid", cJSON_GetNumberValue(cJSON_GetObjectItem(x, "siid")));
			cJSON_AddNumberToObject(y, "piid", cJSON_GetNumberValue(cJSON_GetObjectItem(x, "piid")));
			cJSON_AddNumberToObject(y, "code", E_NODEV);
			cJSON_AddItemToArray(res, y);
		}
		bus_send(r);
		cJSON_Delete(r);
		return;
	}
	if (!strcmp(method, "get_properties") || !strcmp(method, "set_properties")) {
		on_props(id, method[0] == 's', params);
		return;
	}
	if (!strcmp(method, "action")) {
		on_action(id, params);
		return;
	}
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
	cJSON *e = cJSON_AddObjectToObject(r, "error");
	cJSON_AddNumberToObject(e, "code", -32601);
	cJSON_AddStringToObject(e, "message", "method not supported");
	bus_send(r);
	cJSON_Delete(r);
}

static void bus_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	G.bus_retry = now_ms() + 3000;
	if (strlen(G.o->bus) >= sizeof a.sun_path) return;
	strcpy(a.sun_path, G.o->bus);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) return;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return; }
	G.bus = fd;
	/* all sub-device dids: lx06-miot keeps the speaker's own did for itself */
	cJSON *m = cJSON_CreateObject(), *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(m, "id", (double)G.next_id++);
	cJSON_AddStringToObject(m, "method", "local.register");
	cJSON_AddStringToObject(p, "name", "blegw");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "dids"), cJSON_CreateString("*"));
	cJSON *methods = cJSON_AddArrayToObject(p, "methods");
	cJSON_AddItemToArray(methods, cJSON_CreateString("local.catalog"));
	cJSON_AddItemToArray(methods, cJSON_CreateString("bt_gateway_*"));
	cJSON_AddItemToArray(methods, cJSON_CreateString("_local.miot_device_scan"));
	cJSON_AddItemToArray(methods, cJSON_CreateString("_local.mesh_capabilities"));
	cJSON_AddItemToArray(methods, cJSON_CreateString("_local.miot_bind_device"));
	bus_send(m);
	cJSON_Delete(m);
	cloud_call("local.status", NULL, status_done, 0, 0);
	publish_devices();
	G.pub_next = time(NULL) + 5;
	fprintf(stderr, "blegw: on the bus\n");
}

static void fail_requests(void)
{
	/* No caller can receive a completion after this connection is gone. Do
	 * not retain and retransmit writes whose outcome was already reported as
	 * unknown. New requests on a replacement connection get their own scope. */
	while (G.reqs) {
		struct req *q = G.reqs;
		G.reqs = q->next;
		req_free(q);
	}
}

static void bus_read(void)
{
	char *buf = malloc(65537);
	ssize_t r = buf ? recv(G.bus, buf, 65536, MSG_DONTWAIT) : -1;
	if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
		fail_requests();
		fprintf(stderr, "blegw: lx06-miot went away\n");
		close(G.bus);
		G.bus = -1;
		G.scan = (struct discovery){0};
		G.bind.id = 0;	/* nobody to report to; the sessions still end cleanly */
		if (G.probe.until) {
			pb_close(&G.probe.link, 2, now_ms());
			G.probe.id = 0;
		}
		cloud_state(0);
		G.gw_did[0] = 0;
		G.bus_retry = now_ms() + 2000;
		calls_fail_all();
	} else if (r > 0) {
		buf[r] = 0;
		cJSON *m = cJSON_Parse(buf);
#ifdef LX06_TEST_TRACE
		fprintf(stderr, "gateway rx %s\n", m ? cJSON_GetStringValue(cJSON_GetObjectItem(m, "method")) : "invalid");
#endif
		if (m) bus_msg(m);
		cJSON_Delete(m);
	}
	free(buf);
}

/* ---- main loop ---- */

int gw_run(const struct gw_opts *o)
{
	G.o = o;
	G.bus = -1;
	G.bind.fd = -1;
	G.next_id = 1;
	G.ka_interval = KA_DEFAULT_S;
	G.tid = (uint8_t)time(NULL);
	cJSON *k = read_json(o->keys);
	if (k && !mesh_set_keys(k)) fprintf(stderr, "blegw: cached mesh keys (IV index %u)\n", mesh_iv());
	cJSON_Delete(k);
	load_devices();
	G.enabled = 1;
	FILE *ef = fopen(ENABLE_FILE, "r");
	if (ef) { G.enabled = fgetc(ef) != '0'; fclose(ef); }
	if (!G.enabled) fprintf(stderr, "blegw: Bluetooth gateway is off (app switch)\n");
	beacon_init(o->beacons);
	struct mesh_cb cb = { .access = on_access, .beacon = on_beacon, .other_adv = on_other_adv };
	mesh_set_cb(&cb);
	if (!(G.h = hci_open(o->hci)) || hci_scan(G.h, 1, 60)) {
		fprintf(stderr, "blegw: cannot scan on hci%d\n", o->hci);
		hci_close(G.h);
		return 1;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);
	fprintf(stderr, "blegw: gateway started\n");
	while (!quit) {
		if (G.bus < 0 && now_ms() >= G.bus_retry) bus_connect();
		if (G.bus >= 0 && G.cloud && G.gw_did[0] && !G.keys_fresh && now_ms() >= G.keys_retry) keys_fetch();
		if (G.bus >= 0 && time(NULL) >= G.pub_next) {
			publish_devices();
			G.pub_next = time(NULL) + 5;
		}
		keepalive();
		for (struct call **pp = &G.calls; *pp;) {	/* lost answers */
			struct call *c = *pp;
			if (now_ms() < c->deadline) { pp = &c->next; continue; }
			*pp = c->next;
			if (c->cb) c->cb(NULL, NULL, c->arg);
			free(c);
		}
		if (G.enabled) beacon_tick();
		int to = 1000, t;
		if ((t = scan_tick()) >= 0 && t < to) to = t;
		/* no advertising while the kernel scans and connects for a provisioning session */
		if (!G.bind.connecting && (t = mesh_tick(G.h)) >= 0 && t < to) to = t;
		if ((t = tx_due()) >= 0 && t < to) to = t;	/* 0 when it gave mesh_tick something to do */
		if ((t = probe_tick()) >= 0 && t < to) to = t;
		if ((t = bind_tick()) >= 0 && t < to) to = t;
		struct pollfd p[3] = { { .fd = hci_fd(G.h), .events = POLLIN }, { .fd = G.bus, .events = POLLIN },
				       { .fd = G.bind.fd, .events = POLLIN | (G.bind.connecting ? POLLOUT : 0) } };
		if (poll(p, 3, to) < 0 && errno != EINTR) break;
		if (p[0].revents && hci_read(G.h, gateway_adv, NULL) < 0) { fprintf(stderr, "blegw: hci gone\n"); break; }
		if (G.bus >= 0 && p[1].revents) bus_read();
		if (G.bind.fd >= 0 && p[2].fd == G.bind.fd && p[2].revents) bind_io(p[2].revents);
	}
	if (G.bind.fd >= 0) close(G.bind.fd);
	hci_advertise_stop(G.h);
	hci_close(G.h);
	while (G.reqs) { struct req *q = G.reqs; G.reqs = q->next; req_free(q); }
	calls_fail_all();
	if (G.bus >= 0) close(G.bus);
	return 0;
}
