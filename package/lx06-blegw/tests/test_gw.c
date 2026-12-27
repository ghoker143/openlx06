#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/gw.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static int tx_count;
static uint16_t tx_dst[32];
static uint8_t tx_msg[32][16];
static size_t tx_len[32];
static int busfd[2] = { -1, -1 };

int mesh_send(uint16_t dst, const uint8_t *msg, size_t len)
{
	if (tx_count < 32) {
		tx_dst[tx_count] = dst;
		tx_len[tx_count] = len;
		memcpy(tx_msg[tx_count], msg, len > 16 ? 16 : len);
	}
	tx_count++;
	return 0;
}

int mesh_send_keys(uint16_t dst, const uint8_t *msg, size_t len, uint64_t net_id, uint64_t app_id)
{
	(void)net_id; (void)app_id;
	return mesh_send(dst, msg, len);
}

int mesh_have_keys(void) { return 1; }
int mesh_prov_net(uint8_t key[16], uint16_t *idx, uint8_t *flags, uint32_t *iv)
{
	memset(key, 1, 16); *idx = 0; *flags = 0; *iv = 0;
	return 0;
}
void mesh_key_counts(int *nets, int *apps) { *nets = 1; *apps = 1; }
uint32_t mesh_iv(void) { return 0; }
uint16_t mesh_own_addr(void) { return 8; }
int mesh_iv_update(void) { return 0; }
int mesh_key_refresh(void) { return 0; }
int mesh_set_keys(const cJSON *j) { (void)j; return 0; }
void mesh_set_cb(const struct mesh_cb *cb) { (void)cb; }
static int reports;
void mesh_on_adv(void *ctx, const struct hci_adv *a) { (void)ctx; (void)a; reports++; }
int mesh_tick(struct hci *h) { (void)h; return -1; }
static int busy;
int mesh_idle(void) { return !busy; }
static uint8_t frame[31];
int mesh_pb_tick(struct pb_link *l, long long now) { return pb_next(l, now, frame) ? 0 : -1; }

void beacon_init(const char *cache) { (void)cache; }
void beacon_on_adv(void *ctx, const struct hci_adv *a) { (void)ctx; (void)a; }
void beacon_tick(void) {}
void beacon_device_list(cJSON *arr) { (void)arr; }
void beacon_catalog(cJSON *arr) { (void)arr; }
cJSON *beacon_property(const char *did, int siid, int piid) {
	return !strcmp(did, "sensor") && siid == 2 && piid == 1001 ? cJSON_CreateNumber(22.5) : NULL;
}

struct hci *hci_open(int dev) { (void)dev; return (struct hci *)1; }
void hci_close(struct hci *h) { (void)h; }
int hci_fd(const struct hci *h) { (void)h; return -1; }
int hci_scan(struct hci *h, int enable, int interval_ms) { (void)h; (void)enable; (void)interval_ms; return 0; }
int hci_advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms)
{ (void)h; (void)ad; (void)len; (void)interval_ms; return 0; }
int hci_advertise_kick(struct hci *h) { (void)h; return 0; }
int hci_advertise_stop(struct hci *h) { (void)h; return 0; }
int hci_kernel_le(int dev) { (void)dev; return 0; }
int hci_read(struct hci *h, void (*cb)(void *, const struct hci_adv *), void *ctx)
{ (void)h; (void)cb; (void)ctx; return 0; }

static void reset(void)
{
	if (busfd[0] >= 0) close(busfd[0]);
	if (busfd[1] >= 0) close(busfd[1]);
	busfd[0] = busfd[1] = -1;
	memset(&G, 0, sizeof G);
	G.bus = -1;
	G.bind.fd = -1;
	G.enabled = 1;
	G.next_id = 1;
	static const struct gw_opts opts = {
		.hci = 0,
		.bus = "/tmp/lx06-blegw-tests/test-miot.sock",
		.keys = "/tmp/lx06-blegw-tests/test-mesh-keys.json",
		.devices = "/tmp/lx06-blegw-tests/test-mesh-devices.json",
		.beacons = "/tmp/lx06-blegw-tests/test-beacon-devices.json",
	};
	G.o = &opts;
	tx_count = 0;
}

static struct dev *add_dev(const char *did, unsigned pdid, uint16_t addr, int elements)
{
	struct dev *d = &G.dev[G.ndev++];
	memset(d, 0, sizeof *d);
	snprintf(d->did, sizeof d->did, "%s", did);
	d->pdid = pdid;
	d->addr = addr;
	d->ele = elements;
	d->state = L_OK;
	return d;
}

static int bus_listen(void)
{
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, busfd)) return -1;
	G.bus = busfd[0];
	return 0;
}

static cJSON *bus_json(void)
{
	char buf[65537];
	ssize_t n = recv(busfd[1], buf, 65536, MSG_DONTWAIT);
	if (n <= 0) return NULL;
	buf[n] = 0;
	return cJSON_Parse(buf);
}

static int result_code(cJSON *m, int expected)
{
	if (!m) return 0;
	int code = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "code"));
	cJSON_Delete(m);
	return code == expected;
}

static int test_element_addressing(void)
{
	reset();
	struct dev *d = add_dev("multi", 42, 0x100, 3);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 3;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .index = 0, .op = 0x8204 };
	p->r[1] = (struct rule){ .siid = 2, .piid = 2, .fmt = F_U16, .index = 1, .op = 0x824e };
	p->r[2] = (struct rule){ .siid = 3, .piid = 1, .fmt = F_BOOL, .index = 2, .op = 0xc5 };
	struct item it = { .d = d, .r = &p->r[1], .siid = 2, .piid = 2 };
	build_msg(&it);
	CHECK(it.state == I_ACTIVE && it.dst == 0x101 && it.msglen == 2 && it.msg[1] == 0x4b);
	memset(&it, 0, sizeof it);
	it.d = d;
	it.r = &p->r[2];
	build_msg(&it);
	CHECK(it.state == I_ACTIVE && it.dst == 0x100); /* stock vendor-C5 behavior */
	memset(&it, 0, sizeof it);
	it.d = d;
	it.r = &p->r[1];
	it.r = &(struct rule){ .siid = 2, .piid = 2, .fmt = F_U16, .index = 3, .op = 0x824e };
	build_msg(&it);
	CHECK(it.state == I_DONE && it.code == E_NOPROP);

	struct req stack_q = { .id = cJSON_CreateNumber(1), .n = 1, .deadline = now_ms() + 10000 };
	struct req *q = calloc(1, sizeof *q);
	CHECK(q != NULL);
	*q = stack_q;
	q->it[0].d = d;
	q->it[0].r = &p->r[1];
	q->it[0].siid = 2;
	q->it[0].piid = 2;
	build_msg(&q->it[0]);
	q->next = G.reqs;
	G.reqs = q;
	tx_due();
	CHECK(tx_count == 1 && tx_dst[0] == 0x101);
	G.reqs = NULL;
	req_free(q);
	return 0;
}

static int test_element_status_matching(void)
{
	reset();
	struct dev *d = add_dev("multi", 42, 0x100, 2);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 2;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .index = 0, .op = 0x8204 };
	p->r[1] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .index = 1, .op = 0x8204 };
	struct req *q = calloc(1, sizeof *q);
	CHECK(q != NULL);
	q->id = cJSON_CreateNumber(2);
	q->n = 2;
	q->deadline = now_ms() + 10000;
	for (int i = 0; i < 2; i++) {
		q->it[i].d = d;
		q->it[i].r = &p->r[i];
		q->it[i].dst = d->addr + i;
		q->it[i].siid = 2;
		q->it[i].piid = 1;
		q->it[i].state = I_ACTIVE;
	}
	q->next = G.reqs;
	G.reqs = q;
	sig_status(d, 0x101, 0x8204, 1, 1);
	CHECK(q->it[0].state == I_ACTIVE && q->it[1].state == I_DONE);
	CHECK(q->it[1].value && cJSON_IsTrue(q->it[1].value));
	G.reqs = NULL;
	req_free(q);
	return 0;
}

static int test_rule_cache(void)
{
	reset();
	unlink("/tmp/lx06-blegw-tests/test-mesh-devices.json");
	struct dev *d = add_dev("cache-test", 42, 0x100, 2);
	(void)d;
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 1;
	p->r[0] = (struct rule){ .siid = 2, .piid = 2, .fmt = F_U16, .index = 1, .op = 0x824e };
	save_devices();
	G.ndev = G.nprod = 0;
	memset(&G.dev, 0, sizeof G.dev);
	memset(&G.prod, 0, sizeof G.prod);
	load_devices();
	p = prod_get(42, 0);
	CHECK(p && p->n == 1 && p->r[0].index == 1 && p->r[0].op == 0x824e);
	unlink("/tmp/lx06-blegw-tests/test-mesh-devices.json");
	return 0;
}

static int test_sig_present_status(void)
{
	reset();
	CHECK(!bus_listen());
	struct dev *d = add_dev("sig-present", 42, 0x100, 3);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 3;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .op = 0x8204 };
	p->r[1] = (struct rule){ .siid = 2, .piid = 2, .fmt = F_U16, .index = 1, .op = 0x824e };
	p->r[2] = (struct rule){ .siid = 2, .piid = 3, .fmt = F_U16, .index = 2, .op = 0x8266 };
	uint8_t params[9] = {0};
	struct mesh_rx rx = { .akf = 1, .src = d->addr, .params = params };
	for (int i = 0; i < 3; i++) {
		struct item item = { .d = d, .r = &p->r[i], .siid = 2, .piid = i + 1 };
		build_msg(&item);
		CHECK(item.state == I_ACTIVE && item.dst == d->addr + i && item.msglen == 2);
		CHECK(item.msg[0] == 0x82 && item.msg[1] == (i == 0 ? 0x01 : i == 1 ? 0x4b : 0x61));
		memset(params, 0, sizeof params);
		params[0] = i ? 0x34 : 0;
		params[1] = i ? 0x12 : 1;
		params[2] = 0x78;
		params[3] = 0x56;
		rx.src = d->addr + i;
		rx.opcode = p->r[i].op;
		rx.len = i == 0 ? 2 : i == 1 ? 3 : 2;
		on_access(NULL, &rx);
		CHECK(!bus_json()); /* truncated / invalid optional fields */
		rx.len = i == 0 ? 3 : i == 1 ? 5 : 9;
		on_access(NULL, &rx);
		cJSON *m = bus_json();
		cJSON *v = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(m, "params"), 0), "value");
		CHECK(i ? cJSON_GetNumberValue(v) == 0x1234 : cJSON_IsFalse(v));
		cJSON_Delete(m);
	}
	return 0;
}

static void call_action(int id, int siid, int aiid, const char *in)
{
	char json[512];
	snprintf(json, sizeof json,
		 "{\"id\":%d,\"method\":\"action\",\"params\":{\"did\":\"switch\",\"siid\":%d,\"aiid\":%d,\"in\":%s}}",
		 id, siid, aiid, in);
	cJSON *m = cJSON_Parse(json);
	bus_msg(m);
	cJSON_Delete(m);
}

static int test_value_encoding(void)
{
	reset();
	struct dev *d = add_dev("values", 42, 0x100, 1);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 1;
	p->r[0] = (struct rule){ .siid = 2, .piid = 2, .fmt = F_STRING, .index = 0, .op = 0xc5 };
	struct item it = { .d = d, .r = &p->r[0], .siid = 2, .piid = 2, .set = 1 };
	it.value = cJSON_CreateString("hello");
	build_msg(&it);
	CHECK(it.state == I_ACTIVE && it.msglen == 12);
	CHECK(it.msg[0] == 0xc3 && it.msg[5] == 'h' && it.msg[9] == 'o' && it.msg[10] == G.tid - 1 && it.msg[11] == 3);
	cJSON_Delete(it.value);
	memset(&it, 0, sizeof it);
	it.d = d;
	it.r = &p->r[0];
	it.siid = 2;
	it.piid = 2;
	it.set = 1;
	it.value = cJSON_CreateString("hi");
	build_msg(&it);
	CHECK(it.msglen == 11 && it.msg[5] == 'h' && it.msg[6] == 'i' && it.msg[7] == 0 && it.msg[8] == 0 &&
	      it.msg[10] == 3);
	cJSON_Delete(it.value);
	memset(&it, 0, sizeof it);
	it.d = d;
	it.r = &p->r[0];
	it.siid = 2;
	it.piid = 2;
	it.set = 1;
	char longstr[70];
	memset(longstr, 'a', 65);
	longstr[65] = 0;
	it.value = cJSON_CreateString(longstr);
	build_msg(&it);
	CHECK(it.state == I_DONE && it.code == E_VALUE);
	cJSON_Delete(it.value);

	struct rule ur = { .siid = 2, .piid = 3, .fmt = F_U8, .index = 0, .op = 0xc5 };
	memset(&it, 0, sizeof it);
	it.d = d;
	it.r = &ur;
	it.set = 1;
	it.value = cJSON_CreateNumber(300);
	build_msg(&it);
	CHECK(it.state == I_DONE && it.code == E_VALUE);
	cJSON_Delete(it.value);

	cJSON *s = value_json_bytes(F_STRING, (const uint8_t *)"abc\0", 4, 3);
	CHECK(s && cJSON_IsString(s) && !strcmp(s->valuestring, "abc"));
	cJSON_Delete(s);
	uint8_t b[2] = { 0x34, 0x12 };
	cJSON *n = value_json_bytes(F_U16, b, 2, 0);
	CHECK(n && cJSON_GetNumberValue(n) == 0x1234);
	cJSON_Delete(n);
	return 0;
}

static int test_toggle_action(void)
{
	reset();
	CHECK(bus_listen() == 0);
	struct dev *d = add_dev("switch", 21606, 4, 1);
	call_action(100, 2, 1, "[]");
	CHECK(G.actions && G.actions->state == A_ACTIVE);
	uint8_t tid = G.actions->msg[5];
	tx_due();
	CHECK(tx_count == 1 && tx_dst[0] == d->addr && tx_len[0] == 6);
	const uint8_t want[] = { 0xca, 0x8f, 3, 2, 1, tid };
	CHECK(!memcmp(tx_msg[0], want, sizeof want));
	uint8_t wrong[] = { 2, 1, (uint8_t)(tid + 1) };
	struct mesh_rx rx = { .src = d->addr, .akf = 1, .opcode = 0xcb8f03, .params = wrong, .len = sizeof wrong };
	on_access(NULL, &rx);
	CHECK(G.actions != NULL);
	cJSON *m = bus_json();
	CHECK(m == NULL);
	uint8_t right[] = { 2, 1, tid };
	rx.params = right;
	rx.len = sizeof right;
	on_access(NULL, &rx);
	CHECK(G.actions == NULL);
	m = bus_json();
	CHECK(m && cJSON_IsArray(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "out")));
	CHECK(result_code(m, 0));

	cJSON *g = cJSON_Parse("{\"id\":101,\"method\":\"action\",\"params\":{\"did\":\"group.1\",\"siid\":2,\"aiid\":1}}");
	bus_msg(g);
	cJSON_Delete(g);
	CHECK(result_code(bus_json(), E_UNSUPPORTED));
	call_action(102, 2, 1, "[1]");			/* arguments are {piid, value} objects; the rules load first */
	CHECK(G.actions && G.actions->state == A_RULES);
	cJSON *rq = bus_json();				/* _sync.ble_mesh_format_rules */
	CHECK(rq && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(rq, "method")), "_sync.ble_mesh_format_rules"));
	cJSON_Delete(rq);
	struct prod *p = prod_get(21606, 1);
	p->state = L_OK;
	advance_all();
	CHECK(result_code(bus_json(), E_PARAM));
	call_action(105, 2, 1, "{}");
	CHECK(result_code(bus_json(), E_PARAM));
	G.enabled = 0;
	call_action(103, 2, 1, "[]");
	CHECK(result_code(bus_json(), E_NODEV));
	G.enabled = 1;
	call_action(104, 2, 1, "[]");
	CHECK(G.actions != NULL);
	G.actions->deadline = now_ms() - 1;
	advance_all();
	CHECK(result_code(bus_json(), E_TIMEOUT));
	return 0;
}

static int test_action_arguments(void)
{
	reset();
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 5;
	p->r[0] = (struct rule){ .siid = 5, .piid = 1, .fmt = F_U8, .op = 0xc5 };
	p->r[1] = (struct rule){ .siid = 5, .piid = 2, .fmt = F_U16, .op = 0xc5 };
	p->r[2] = (struct rule){ .siid = 5, .piid = 3, .fmt = F_BOOL, .op = 0xc5 };
	p->r[3] = (struct rule){ .siid = 5, .piid = 4, .fmt = F_STRING, .op = 0xc5 };
	p->r[4] = (struct rule){ .siid = 5, .piid = 5, .fmt = F_FLOAT, .op = 0xc5 };
	uint8_t m[12];
	size_t n = 0;
	cJSON *in = cJSON_Parse("[{\"piid\":2,\"value\":4660}]");	/* one argument: padded to 8 */
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == 0 && n == 11);
	const uint8_t one[] = { 0xca, 0x8f, 3, 5, 3, 9, 2, 0x34, 0x12, 0, 0 };
	CHECK(!memcmp(m, one, sizeof one));
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":1,\"value\":7},{\"piid\":3,\"value\":true}]");	/* exact length */
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == 0 && n == 10);
	const uint8_t two[] = { 0xca, 0x8f, 3, 5, 3, 9, 1, 7, 3, 1 };
	CHECK(!memcmp(m, two, sizeof two));
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":5,\"value\":1.5}]");
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == 0 && n == 11 && m[6] == 5 && m[10] == 0x3f && m[9] == 0xc0);
	cJSON_Delete(in);
	in = cJSON_Parse("[]");
	CHECK(action_encode(NULL, 2, 1, 4, in, m, &n) == 0 && n == 6);
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":5,\"value\":1},{\"piid\":2,\"value\":1}]");	/* 3+5+3 > 8 */
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == E_PARAM);
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":4,\"value\":\"x\"}]");	/* strings do not fit an action */
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == E_VALUE);
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":1,\"value\":300}]");
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == E_VALUE);
	cJSON_Delete(in);
	in = cJSON_Parse("[{\"piid\":9,\"value\":1}]");
	CHECK(action_encode(p, 5, 3, 9, in, m, &n) == E_PARAM);
	cJSON_Delete(in);

	/* end to end: rules loaded, sent with the exact length, acked by siid/aiid/tid */
	CHECK(bus_listen() == 0);
	struct dev *d = add_dev("switch", 42, 0x20, 1);
	call_action(200, 5, 3, "[{\"piid\":1,\"value\":2}]");
	CHECK(G.actions && G.actions->state == A_ACTIVE && G.actions->msglen == 11);
	tx_due();
	CHECK(tx_count == 1 && tx_dst[0] == d->addr && tx_len[0] == 11 && tx_msg[0][6] == 1 && tx_msg[0][7] == 2);
	uint8_t ack[] = { 5, 3, G.actions->msg[5] };
	struct mesh_rx rx = { .src = d->addr, .akf = 1, .opcode = 0xcb8f03, .params = ack, .len = sizeof ack };
	on_access(NULL, &rx);
	CHECK(!G.actions && result_code(bus_json(), 0));
	return 0;
}

static int test_batch_and_disconnect(void)
{
	reset();
	CHECK(bus_listen() == 0);
	add_dev("lamp", 42, 0x100, 1);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .op = 0xc5 };
	p->n = 1;
	cJSON *id = cJSON_CreateNumber(1), *params = cJSON_CreateArray();
	cJSON *item = cJSON_CreateObject();
	cJSON_AddStringToObject(item, "did", "lamp");
	cJSON_AddNumberToObject(item, "siid", 2);
	cJSON_AddNumberToObject(item, "piid", 1);
	cJSON_AddBoolToObject(item, "value", 1);
	cJSON_AddItemToArray(params, item);
	on_props(id, 1, params);
	tx_due();
	CHECK(tx_count == 1 && G.reqs != NULL);
	/* A newer set supersedes an unacknowledged one. It must not be reported
	 * as an applied write when no device performed it. */
	on_props(cJSON_CreateNumber(2), 1, params);
	CHECK(G.reqs != NULL);
	advance_all();
	cJSON *reply = bus_json();
	CHECK(reply != NULL);
	cJSON *items = cJSON_GetObjectItem(reply, "result");
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(items, 0), "code")) == E_SUPERSEDED);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(reply, "id")) == 1);
	cJSON_Delete(reply);
	on_props(cJSON_CreateNumber(3), 1, params);
	CHECK(G.reqs != NULL);
	close(busfd[0]);
	G.bus = busfd[0] = -1;
	bus_read();
	CHECK(G.reqs == NULL);
	cJSON_Delete(id);
	cJSON_Delete(params);
	return 0;
}

static int test_beacon_read_never_mesh(void)
{
	reset();
	cJSON *params = cJSON_CreateArray(), *item = cJSON_CreateObject();
	cJSON_AddStringToObject(item, "did", "sensor");
	cJSON_AddNumberToObject(item, "siid", 2);
	cJSON_AddNumberToObject(item, "piid", 1001);
	cJSON_AddItemToArray(params, item);
	on_props(cJSON_CreateNumber(1), 0, params);
	CHECK(!G.reqs && tx_count == 0);
	cJSON_Delete(params);
	return 0;
}

static int test_device_list_snapshot(void)
{
	reset();
	CHECK(bus_listen() == 0);
	struct dev *d = add_dev("mesh-list-1", 42, 0x100, 1);
	d->heard = 1;
	d->rssi = -51;
	d->seen = time(NULL);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	snprintf(p->name, sizeof p->name, "Lamp");
	publish_devices();
	cJSON *m = bus_json();
	CHECK(m && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "method")), "local.device_list"));
	cJSON *arr = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "devices");
	CHECK(cJSON_IsArray(arr) && cJSON_GetArraySize(arr) == 1);
	cJSON *x = cJSON_GetArrayItem(arr, 0);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "did")), "mesh-list-1"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "type")), "mesh"));
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(x, "online")));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(x, "rssi")) == -51);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "name")), "Lamp"));
	cJSON_Delete(m);

	/* stale device without recent traffic is offline and still listed */
	d->heard = 0;
	d->seen = time(NULL) - 7200;
	publish_devices();
	m = bus_json();
	CHECK(m != NULL);
	x = cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "devices"), 0);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "online")));
	cJSON_Delete(m);
	return 0;
}

static void reply(cJSON *request, const char *json)
{
	cJSON *m = cJSON_Parse(json);
	cJSON_AddItemToObject(m, "id", cJSON_Duplicate(cJSON_GetObjectItem(request, "id"), 1));
	bus_msg(m);
	cJSON_Delete(m);
	cJSON_Delete(request);
}

static int heartbeat(cJSON *m, int type, int count)
{
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	return method && !strcmp(method, "_sync.ble_mesh_keep_alive") &&
	       cJSON_GetNumberValue(cJSON_GetObjectItem(m, "uptype")) == type &&
	       cJSON_GetArraySize(cJSON_GetObjectItem(m, "params")) == count;
}

static int test_keepalive(void)
{
	reset();
	CHECK(!bus_listen());
	cloud_state(1);
	G.keys_fresh = 1;
	struct dev *d = add_dev("first", 42, 4, 1);
	add_dev("second", 42, 5, 1);
	struct mesh_rx rx = { .src = 4, .akf = 1, .rssi = -45, .ttl = 7 };
	on_access(NULL, &rx);
	keepalive();
	cJSON *m = bus_json();
	CHECK(heartbeat(m, 1, 1));
	on_access(NULL, &rx);
	keepalive();
	CHECK(!bus_json()); /* no duplicate while in flight */
	reply(m, "{\"error\":{\"code\":-1}}");
	keepalive();
	CHECK(!bus_json() && d->ka_due > now_ms());
	d->ka_due = 0;
	keepalive();
	m = bus_json();
	CHECK(heartbeat(m, 1, 1));
	on_access(NULL, &rx);
	reply(m, "{\"result\":{\"report_interval\":1200}}");
	CHECK(d->ka_due > now_ms() + 1199000);
	rx.src = 5;
	on_access(NULL, &rx);
	keepalive();
	m = bus_json();
	CHECK(heartbeat(m, 1, 1)); /* second lamp does not wait for the first */
	reply(m, "{\"result\":{}}");
	d->ka_due = 0;
	keepalive();
	m = bus_json();
	CHECK(heartbeat(m, 2, 1)); /* observation received during the successful retry */
	cJSON_Delete(m);
	calls_fail_all(); /* no reply */
	CHECK(d->ka_due > now_ms());
	d->ka_due = 0;
	keepalive();
	m = bus_json();
	CHECK(heartbeat(m, 2, 1));
	reply(m, "{\"result\":{}}");
	d->ka_due = 0;
	keepalive();
	CHECK(!bus_json());
	return 0;
}

static int test_rebind(void)
{
	reset();
	CHECK(!bus_listen());
	cloud_state(1);
	G.keys_fresh = 1;
	add_dev("stale", 42, 6, 1)->seen = time(NULL) - 3601;
	add_dev("recent", 42, 4, 1);
	struct mesh_rx rx = { .src = 4, .akf = 1, .rssi = -46 };
	on_access(NULL, &rx);
	keepalive();
	cJSON *old = bus_json();
	CHECK(heartbeat(old, 1, 1));
	cJSON *event = cJSON_Parse("{\"method\":\"local.status\",\"params\":\"cloud_offline\"}");
	bus_msg(event);
	cJSON_Delete(event);
	cJSON *status = cJSON_Parse("{\"cloud\":\"online\",\"did\":\"speaker\"}");
	status_done(status, NULL, 0);
	cJSON_Delete(status);
	CHECK(G.cloud && !G.keys_fresh && !G.keys_retry);
	keys_fetch();
	cJSON *m = bus_json();
	CHECK(m && cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "uni_address")) == 8);
	reply(m, "{\"result\":{\"uni_address\":8}}");
	for (int i = 0; i < 2; i++) {
		m = bus_json();
		CHECK(m);
		reply(m, "{\"result\":{}}");
	}
	CHECK(G.keys_fresh);
	unlink(G.o->keys);
	keepalive();
	m = bus_json();
	CHECK(heartbeat(m, 1, 1));
	reply(old, "{\"result\":{\"report_interval\":3600}}");
	CHECK(G.ka_interval == KA_DEFAULT_S);
	reply(m, "{\"result\":{}}");
	CHECK(G.dev[1].reported && !G.dev[0].reported);
	return 0;
}

static int test_first_packet_before_lookup(void)
{
	reset();
	CHECK(!bus_listen());
	cloud_state(1);
	G.keys_fresh = 1;
	prod_get(42, 1)->state = L_OK;
	struct mesh_rx rx = { .src = 4, .akf = 1, .rssi = -46, .ttl = 5 };
	on_access(NULL, &rx);
	cJSON *q = bus_json();
	CHECK(q && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(q, "method")), "_sync.ble_mesh_query_dev"));
	keepalive();
	CHECK(!bus_json());
	reply(q, "{\"result\":{\"did\":\"new-lamp\",\"pri_address\":4,\"ele_num\":1,\"pdid\":42}}");
	unlink(G.o->devices);
	keepalive();
	cJSON *m = bus_json();
	CHECK(heartbeat(m, 1, 1));
	cJSON *x = cJSON_GetArrayItem(cJSON_GetObjectItem(m, "params"), 0);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(x, "rssi")) == -46);
	reply(m, "{\"result\":{\"code\":-1}}");
	CHECK(G.dev[0].heard && !G.dev[0].reported && G.dev[0].ka_due > now_ms());
	return 0;
}

static int test_scan(void)
{
	reset();
	CHECK(!bus_listen());
	cJSON *q = cJSON_Parse("{\"id\":9,\"method\":\"_local.miot_device_scan\",\"params\":{\"scan_timeout\":2,\"rssi_threshold\":-65}}");
	G.enabled = 0;
	bus_msg(q);
	cJSON *r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error") && !G.scan.deadline);
	cJSON_Delete(r);
	G.enabled = 1;
	bus_msg(q);
	r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "result") && scan_tick() > 0);
	cJSON_Delete(r);
	bus_msg(q);
	r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error"));
	cJSON_Delete(r);
	cJSON_Delete(q);
	strcpy(prod_get(0x1234, 1)->name, "test lamp");
	uint8_t mi[] = {2,1,6,16,0x16,0x95,0xfe,0x90,0x54,0x34,0x12,1,6,5,4,3,2,1,0,0};
	struct hci_adv a = {.data = mi, .len = sizeof mi, .rssi = -66};
	reports = 0;
	gateway_adv(NULL, &a);
	a.rssi = -45;
	mi[18] = 0x0c; /* observed on the already provisioned 21606 lamps */
	gateway_adv(NULL, &a);
	mi[18] = 0x01;
	a.len--;
	gateway_adv(NULL, &a);
	CHECK(!G.scan.count);
	a.len++;
	gateway_adv(NULL, &a);
	CHECK(G.scan.count == 1);
	uint8_t adv[] = {20,0x2b,0,3,0x8f,0x12,0x34,0,0,0,0,0,0,6,5,4,3,2,1,0,0};
	a.data = adv; a.len = sizeof adv;
	gateway_adv(NULL, &a);
	CHECK(G.scan.count == 1);
	adv[3] = 0x12;
	gateway_adv(NULL, &a);
	CHECK(G.scan.count == 2 && !G.ndev && reports == 6);
	G.scan.deadline = now_ms();
	CHECK(scan_tick() == -1 && !G.scan.deadline);
	r = bus_json();
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "_local.miot_device_scan_result"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(r, "id")) == 9);
	cJSON *arr = cJSON_GetObjectItem(r, "params"), *x = cJSON_GetArrayItem(arr, 0);
	CHECK(cJSON_GetArraySize(arr) == 2 && cJSON_GetNumberValue(cJSON_GetObjectItem(x, "pid")) == 0x1234);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "friendly_name")), "test lamp"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "mac")), "01:02:03:04:05:06"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "uuid")), "038f1234000000000000060504030201"));
	cJSON_Delete(r);
	CHECK(scan_tick() == -1 && !bus_json());
	return 0;
}

static int test_scan_limits(void)
{
	reset();
	cJSON *p = cJSON_Parse("{\"scan_timeout\":0}");
	CHECK(discovery_start(&G.scan, 1, p, 123) == -32602);
	cJSON_DeleteItemFromObject(p, "scan_timeout");
	CHECK(!discovery_start(&G.scan, 1, p, 123) && G.scan.deadline == 20123);
	cJSON_Delete(p);
	uint8_t adv[25] = {24, 0x2b, 0, 1};
	struct hci_adv a = {.data = adv, .len = sizeof adv, .rssi = -80};
	for (int i = 0; i < 12; i++) {
		adv[4] = i;
		discovery_receive(&G.scan, &a, 200);
	}
	CHECK(G.scan.count == 10 && G.scan.nodes[0].uuid[1] == 0);
	a.rssi = -60;
	discovery_receive(&G.scan, &a, 20123);
	CHECK(G.scan.nodes[0].uuid[1] == 0);
	discovery_receive(&G.scan, &a, 20122);
	CHECK(G.scan.nodes[0].uuid[1] == 11 && G.scan.count == 10);
	return 0;
}

static int test_capabilities(void)
{
	reset();
	CHECK(!bus_listen());
	cJSON *q = cJSON_Parse("{\"id\":4,\"method\":\"_local.mesh_capabilities\",\"params\":{\"uuid\":\"01000000000000000000000000000000\"}}");
	G.scan.count = 1;
	G.scan.nodes[0].uuid[0] = 1;
	G.scan.valid_until = now_ms();
	bus_msg(q);
	cJSON *r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error") && !G.probe.until);
	cJSON_Delete(r);
	G.scan.valid_until += 60000;
	bus_msg(q);
	cJSON_Delete(q);
	CHECK(!probe_tick() && frame[7] == 3 && !bus_json());
	frame[0] = 7; frame[7] = 7;
	struct hci_adv a = { .data = frame, .len = 8 };
	gateway_adv(NULL, &a);
	CHECK(!probe_tick() && frame[7] == 0 && frame[9] == 2 && frame[10] == 0x14);
	frame[0] = 22; frame[6] = 0x80; frame[9] = 12; frame[10] = 0x7a;
	memcpy(frame + 11, (uint8_t[]){1,1,0,1,1,1,0,0,0,0,0,0}, 12);
	uint8_t combined[26] = {2, 1, 6};
	memcpy(combined + 3, frame, 23);
	a.data = combined;
	a.len = sizeof combined;
	gateway_adv(NULL, &a);
	CHECK(!probe_tick() && frame[7] == 1 && frame[6] == 0x80);
	for (int i = 0; i < 3; i++) {
		G.probe.link.due = 0;
		CHECK(!probe_tick() && frame[7] == 11 && frame[8] == 2);
	}
	r = bus_json();
	cJSON *caps = cJSON_GetObjectItem(r, "result");
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(caps, "elements")) == 1);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(caps, "static_oob")) == 1);
	CHECK(!G.probe.until && !G.ndev && !G.calls);
	cJSON_Delete(r);
	return 0;
}

static int test_bind_request(void)
{
	reset();
	CHECK(!bus_listen());
	cJSON *q = cJSON_Parse("{\"id\":5,\"method\":\"_local.miot_bind_device\",\"params\":{}}");
	bus_msg(q);	/* no scan yet */
	cJSON *r = bus_json();
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")) == -32602 && !G.bind.active);
	cJSON_Delete(r);
	G.scan.count = 2;
	G.scan.nodes[0].uuid[0] = 1;
	G.scan.nodes[0].pid = 21606;
	G.scan.nodes[1].uuid[0] = 2;
	G.scan.valid_until = now_ms() + 60000;
	cJSON *one = cJSON_Parse("{\"id\":6,\"method\":\"_local.miot_bind_device\",\"params\":{\"uuid\":\"03000000000000000000000000000000\"}}");
	bus_msg(one);	/* not a candidate */
	r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error") && !G.bind.active);
	cJSON_Delete(r);
	cJSON_ReplaceItemInObject(cJSON_GetObjectItem(one, "params"), "uuid", cJSON_CreateString("01000000000000000000000000000000"));
	/* cloud offline: accepted, then reported as failed right away; candidates are spent */
	bus_msg(one);
	r = bus_json();
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "result")), "ok"));
	cJSON_Delete(r);
	r = bus_json();
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "_local.miot_bind_device_result"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(r, "id")) == 6);
	cJSON *p = cJSON_GetObjectItem(r, "params"), *f = cJSON_GetArrayItem(cJSON_GetObjectItem(p, "failed"), 0);
	CHECK(!cJSON_GetArraySize(cJSON_GetObjectItem(p, "succeeded")) && cJSON_GetArraySize(cJSON_GetObjectItem(p, "failed")) == 1);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(f, "error")), "cloud offline"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(f, "pid")) == 21606 && !G.bind.active && G.bind.fd < 0);
	cJSON_Delete(r);
	bus_msg(q);	/* the scan result was used */
	r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error"));
	cJSON_Delete(r);
	/* busy while a session runs; a scan is refused too */
	G.bind.active = 1;
	G.scan.valid_until = now_ms() + 60000;
	bus_msg(q);
	r = bus_json();
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")) == -32001);
	cJSON_Delete(r);
	cJSON *scan = cJSON_Parse("{\"id\":7,\"method\":\"_local.miot_device_scan\",\"params\":{}}");
	bus_msg(scan);
	r = bus_json();
	CHECK(cJSON_GetObjectItem(r, "error") && !G.scan.deadline);
	cJSON_Delete(r);
	cJSON_Delete(scan);
	G.bind.active = 0;
	cJSON_Delete(q);
	cJSON_Delete(one);
	return 0;
}

/* one message is aired, the devices have had time to answer */
static void aired(void)
{
	busy = 0;
	for (struct req *q = G.reqs; q; q = q->next)
		for (int i = 0; i < q->n; i++) if (q->it[i].tries) q->it[i].next_tx = 0;
	tx_due();
	busy = 1;
}

static void ask(int id, const char *did, int set, int value, int piid)
{
	cJSON *n = cJSON_CreateNumber(id), *a = cJSON_CreateArray(), *x = cJSON_CreateObject();
	cJSON_AddStringToObject(x, "did", did);
	cJSON_AddNumberToObject(x, "siid", 2);
	cJSON_AddNumberToObject(x, "piid", piid);
	if (set) cJSON_AddBoolToObject(x, "value", value);
	cJSON_AddItemToArray(a, x);
	on_props(n, set, a);
	cJSON_Delete(n);
	cJSON_Delete(a);
}

/* The user begins to speak, two switches are read, and then a command comes: seen live, it waited 9.6 s behind
 * the reads and had been given up before it was aired. */
static int test_one_message_at_a_time(void)
{
	reset();
	CHECK(bus_listen() == 0);
	struct dev *one = add_dev("one", 42, 0x100, 1), *two = add_dev("two", 42, 0x200, 1);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 4;
	for (int i = 0; i < 4; i++) p->r[i] = (struct rule){ .siid = 2, .piid = i + 1, .fmt = F_BOOL, .op = 0xc5 };
	for (int i = 0; i < 4; i++) { ask(10 + i, "one", 0, 0, i + 1); ask(20 + i, "two", 0, 0, i + 1); }
	aired();
	CHECK(tx_count == 1);
	for (int i = 0; i < 50; i++) tx_due();
	CHECK(tx_count == 1);				/* the radio is busy: nothing piles up, no try is counted */
	for (int i = 1; i < 8; i++) aired();
	for (int i = 0; i < 8; i++)
		for (int k = 0; k < i; k++) CHECK(tx_dst[i] != tx_dst[k] || memcmp(tx_msg[i], tx_msg[k], 5));	/* in turn */
	ask(1, "one", 1, 1, 1);
	aired();
	CHECK(tx_count == 9 && tx_dst[8] == one->addr && tx_msg[8][0] == 0xc3 && tx_msg[8][5] == 1);
	ask(2, "one", 1, 0, 1);				/* the old value is never aired again */
	aired();
	aired();
	CHECK(tx_count == 11 && tx_msg[9][0] == 0xc3 && tx_msg[9][5] == 0 && tx_msg[10][0] == 0xc3 && tx_msg[10][5] == 0);
	uint8_t off = 0;
	status_bytes(one, one->addr, 2, 1, &off, 1, 1);	/* answers the command and the read of it */
	for (int i = 0; i < 7; i++) aired();
	for (int i = 11; i < 18; i++) CHECK(tx_msg[i][0] == 0xc1 && (tx_dst[i] == two->addr || tx_msg[i][3] != 2 || tx_msg[i][4] != 1));

	/* the same question of two askers is aired once */
	for (struct req *q; (q = G.reqs);) { G.reqs = q->next; req_free(q); }
	tx_count = 0;
	ask(30, "two", 0, 0, 1);
	ask(31, "two", 0, 0, 1);
	busy = 0;
	tx_due();
	tx_due();
	CHECK(tx_count == 1 && G.reqs->it[0].tries == 1 && G.reqs->next->it[0].tries == 1);
	/* 12 of them without an answer */
	for (int i = 0; i < 30 && G.reqs; i++) aired();
	aired();
	CHECK(tx_count == 12 && !G.reqs);
	busy = 0;
	close(busfd[0]);
	close(busfd[1]);
	G.bus = -1;
	return 0;
}

static int changes(void)
{
	int n = 0;
	for (cJSON *m; (m = bus_json()); cJSON_Delete(m)) {
		const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
		n += s && !strcmp(s, "properties_changed");
	}
	return n;
}

static int test_pressed_while_read(void)
{
	reset();
	CHECK(bus_listen() == 0);
	struct dev *d = add_dev("pressed", 42, 0x100, 1);
	struct prod *p = prod_get(42, 1);
	p->state = L_OK;
	p->n = 1;
	p->r[0] = (struct rule){ .siid = 2, .piid = 1, .fmt = F_BOOL, .op = 0xc5 };
	uint8_t on = 1, off = 0;
	ask(1, "pressed", 0, 0, 1);
	status_bytes(d, d->addr, 2, 1, &off, 1, 1);
	CHECK(!G.reqs && changes() == 0);		/* an answer, no news */
	status_bytes(d, d->addr, 2, 1, &off, 1, 1);
	CHECK(changes() == 1);				/* published by the device: passed on once */
	status_bytes(d, d->addr, 2, 1, &off, 1, 1);
	CHECK(changes() == 0);
	ask(2, "pressed", 0, 0, 1);
	status_bytes(d, d->addr, 2, 1, &on, 1, 1);
	CHECK(!G.reqs && changes() == 1);		/* the answer to the read is also the only news of the press */
	status_bytes(d, d->addr, 2, 1, &on, 1, 1);
	CHECK(changes() == 0);
	close(busfd[0]);
	close(busfd[1]);
	G.bus = -1;
	return 0;
}

int main(void)
{
	struct { const char *name; int (*fn)(void); } tests[] = {
		{ "element addressing", test_element_addressing },
		{ "element status matching", test_element_status_matching },
		{ "SIG current values during transitions and status lengths", test_sig_present_status },
		{ "rule cache", test_rule_cache },
		{ "value encoding", test_value_encoding },
		{ "toggle action", test_toggle_action },
		{ "action arguments", test_action_arguments },
		{ "batch superseding and disconnect cleanup", test_batch_and_disconnect },
		{ "one message at a time, commands first", test_one_message_at_a_time },
		{ "a switch pressed while it is read", test_pressed_while_read },
		{ "beacon cached read never enters Mesh", test_beacon_read_never_mesh },
		{ "device list snapshot", test_device_list_snapshot },
		{ "fast and periodic keepalive, failure and timeout", test_keepalive },
		{ "rebind and late keepalive reply", test_rebind },
		{ "first packet before device lookup", test_first_packet_before_lookup },
		{ "unprovisioned scan, dedup, isolation and timeout", test_scan },
		{ "scan input and candidate limits", test_scan_limits },
		{ "recent candidate capability probe", test_capabilities },
		{ "bind request, candidates, report and busy", test_bind_request },
	};
	for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
		if (tests[i].fn()) return 1;
		printf("ok: %s\n", tests[i].name);
	}
	printf("%zu mesh gateway tests passed\n", sizeof tests / sizeof tests[0]);
	return 0;
}
