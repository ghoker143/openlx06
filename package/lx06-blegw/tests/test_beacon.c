#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Include the implementation so its static parsers and report functions can be tested without a device. */
#include "../src/beacon.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static int sent, spec_calls, raw_calls, spec_offsets[8];
static int reported;
static cJSON *last_msg, *last_report;

static void add_prop(cJSON *res, int siid, int piid, int intvl, double delta, const char *type)
{
	cJSON *a = cJSON_GetObjectItem(res, "pidrule"), *x = cJSON_CreateObject();
	cJSON_AddNumberToObject(x, "siid", siid);
	cJSON_AddNumberToObject(x, "piid", piid);
	cJSON_AddNumberToObject(x, "intvl", intvl);
	cJSON_AddNumberToObject(x, "delta", delta);
	cJSON_AddStringToObject(x, "type", type);
	cJSON_AddItemToArray(a, x);
}

static void add_event(cJSON *res, int siid, int eiid, int intvl, int with_args)
{
	cJSON *a = cJSON_GetObjectItem(res, "eidrule"), *x = cJSON_CreateObject(), *args;
	cJSON_AddNumberToObject(x, "siid", siid);
	cJSON_AddNumberToObject(x, "eiid", eiid);
	cJSON_AddNumberToObject(x, "intvl", intvl);
	cJSON_AddNumberToObject(x, "delta", 0);
	args = cJSON_AddArrayToObject(x, "piids");
	if (with_args) {
		const char *types[] = { "uint8", "uint32", "uint32" };
		for (int i = 0; i < 3; i++) {
			cJSON *p = cJSON_CreateObject();
			cJSON_AddNumberToObject(p, "piid", i + 1);
			cJSON_AddStringToObject(p, "type", types[i]);
			cJSON_AddItemToArray(args, p);
		}
	}
	cJSON_AddItemToArray(a, x);
}

static void add_args(cJSON *res, int n, const int *piids, const char *const *types)
{
	cJSON *a = cJSON_GetObjectItem(res, "eidrule");
	cJSON *args = cJSON_GetObjectItem(cJSON_GetArrayItem(a, cJSON_GetArraySize(a) - 1), "piids");
	for (int i = 0; i < n; i++) {
		cJSON *p = cJSON_CreateObject();
		cJSON_AddNumberToObject(p, "piid", piids[i]);
		cJSON_AddStringToObject(p, "type", types[i]);
		cJSON_AddItemToArray(args, p);
	}
}

static cJSON *spec_reply(unsigned pdid, int offset)
{
	cJSON *res = cJSON_CreateObject();
	cJSON_AddNumberToObject(res, "ttl", 1800);
	cJSON_AddArrayToObject(res, "pidrule");
	cJSON_AddArrayToObject(res, "eidrule");
	if (pdid == 18628) {
		cJSON_AddNumberToObject(res, "size", 6);
		if (!offset) {
			add_prop(res, 3, 1021, 600, 1, "uint8");
			add_prop(res, 4, 1003, 600, 1, "uint8");
			add_prop(res, 4, 1034, 600, 1, "uint8");
			add_event(res, 2, 1007, 0, 0);
			add_event(res, 2, 1020, 0, 0);
			add_args(res, 5, (int[]){ 1, 2, 3, 4, 5 },
				 (const char *[]){ "uint8", "uint8", "uint8", "uint16", "uint32" });
		} else if (offset == 5) {
			add_event(res, 5, 1006, 0, 0);
			add_args(res, 1, (int[]){ 1 }, (const char *[]){ "uint32" });
		}
	} else if (pdid == 12505) {
		cJSON_AddNumberToObject(res, "size", 2);
		add_prop(res, 2, 1042, 600, 1, "uint8");
		add_event(res, 11, 1022, 0, 1);
	}
	return res;
}

static cJSON *raw_reply(unsigned pdid)
{
	if (pdid == 0x1234) {
		cJSON *res = cJSON_CreateObject(), *a, *x;
		cJSON_AddNumberToObject(res, "ttl", 1800);
		a = cJSON_AddArrayToObject(res, "upRule");
		x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "eid", 0x1001);
		cJSON_AddNumberToObject(x, "intvl", 0);
		cJSON_AddNumberToObject(x, "delta", 0);
		cJSON_AddItemToArray(a, x);
		return res;
	}
	if (pdid != 18628) return NULL;
	static const unsigned ids[] = { 18951, 18964, 19477, 20483, 20514, 22022 };
	cJSON *res = cJSON_CreateObject(), *a;
	cJSON_AddNumberToObject(res, "ttl", 1800);
	a = cJSON_AddArrayToObject(res, "upRule");
	for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		cJSON *x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "eid", ids[i]);
		cJSON_AddNumberToObject(x, "intvl", i == 3 || i == 4 ? 600 : 0);
		cJSON_AddNumberToObject(x, "delta", 0);
		cJSON_AddItemToArray(a, x);
	}
	return res;
}

int gw_online(void) { return 1; }

void gw_call(const char *method, cJSON *params, int uptype, void (*cb)(cJSON *, cJSON *, intptr_t), intptr_t arg)
{
	(void)uptype;
	unsigned pdid = (unsigned)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "pdid"));
	int offset = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "offset"));
	cJSON *res = NULL, *err = NULL;
	if (!strcmp(method, "_sync.ble_spec_query_prod")) {
		if (spec_calls < 8) spec_offsets[spec_calls] = offset;
		spec_calls++;
		res = spec_reply(pdid, offset);
	} else if (!strcmp(method, "_sync.ble_query_prod")) {
		raw_calls++;
		res = raw_reply(pdid);
		if (!res) {
			err = cJSON_CreateObject();
			cJSON_AddNumberToObject(err, "code", -7);
		}
	}
	if (cb) cb(res, err, arg);
	cJSON_Delete(res);
	cJSON_Delete(err);
	cJSON_Delete(params);
}

void gw_send(cJSON *m)
{
	sent++;
	cJSON_Delete(last_msg);
	last_msg = m;
}

void gw_report(cJSON *m)
{
	reported++;
	cJSON_Delete(last_report);
	last_report = m;
}

void gw_call_logged(const char *method, cJSON *params, int uptype)
{
	(void)method; (void)uptype;
	cJSON_Delete(params);
}

void gw_log_reply(const char *method, cJSON *result, cJSON *error)
{
	(void)method; (void)result; (void)error;
}

static void reset(void)
{
	memset(&B, 0, sizeof B);
	cJSON_Delete(last_msg);
	cJSON_Delete(last_report);
	last_msg = last_report = NULL;
	reported = sent = spec_calls = raw_calls = 0;
	memset(spec_offsets, 0, sizeof spec_offsets);
}

static struct bdev *device(unsigned pdid, int spec)
{
	B.n = 1;
	B.d[0].pdid = pdid;
	B.d[0].spec = spec;
	strcpy(B.d[0].did, "test-device");
	return &B.d[0];
}

static int method_is(const char *method)
{
	const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(last_msg, "method"));
	return s && !strcmp(s, method);
}

static int seal_ccm(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *in, size_t n,
		    uint8_t *out, uint8_t tag[4])
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	static const uint8_t aad = 0x11;
	int len, ok = c && EVP_EncryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) &&
	      EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_IVLEN, 12, NULL) &&
	      EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_SET_TAG, 4, NULL) &&
	      EVP_EncryptInit_ex(c, NULL, NULL, key, nonce) && EVP_EncryptUpdate(c, NULL, &len, NULL, (int)n) &&
	      EVP_EncryptUpdate(c, NULL, &len, &aad, 1) && EVP_EncryptUpdate(c, out, &len, in, (int)n) >= 0 &&
	      EVP_EncryptFinal_ex(c, out + len, &len) >= 0 && EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_CCM_GET_TAG, 4, tag);
	EVP_CIPHER_CTX_free(c);
	return ok ? 0 : -1;
}

static size_t hex2bin(const char *s, uint8_t *out)
{
	size_t n = 0;
	while (s[0] && s[1]) {
		unsigned v;
		if (sscanf(s, "%2x", &v) != 1) return 0;
		out[n++] = (uint8_t)v;
		s += 2;
	}
	return n;
}

static struct bdev *legacy_device(void)
{
	struct bdev *d = device(0x1234, 0);
	for (int i = 0; i < 6; i++) d->addr[i] = (uint8_t)(i + 1);
	if (set_key(d, "000102030405060708090a0b")) return NULL;
	d->state = S_AUTHED;
	d->expire = time(NULL) + 1800;
	d->last_cnt = -1;
	return d;
}

static int test_legacy_frames(void)
{
	static const char *frames[] = {
		"58203412420605040302012de43a995d4d010203a5",
		"58303412420605040302012745b0440c3b010203a5",
		"502034124206050403020101100300ff04",
	};
	const uint8_t expanded[16] = { 0, 1, 2, 3, 4, 5, 0x8d, 0x3d, 0x3c, 0x97, 6, 7, 8, 9, 10, 11 };
	for (size_t i = 0; i < sizeof frames / sizeof frames[0]; i++) {
		reset();
		struct bdev *d = legacy_device();
		CHECK(d && !memcmp(d->key, expanded, 16));
		uint8_t frame[64];
		size_t n = hex2bin(frames[i], frame);
		CHECK(n > 10);
		struct hci_adv adv = { 0 };
		mibeacon(&adv, frame, n);
		CHECK(sent == 1 && method_is("_async.ble_event"));
		cJSON *params = cJSON_GetObjectItem(last_msg, "params");
		cJSON *event = cJSON_GetArrayItem(cJSON_GetObjectItem(params, "evt"), 0);
		CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(event, "eid")) == 0x1001);
		CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(event, "edata")), "00ff04"));
		CHECK(d->last_cnt == 0x42 && d->last_ext == (i < 2 ? 0x030201 : 0));
		mibeacon(&adv, frame, n);
		CHECK(sent == 1);
	}

	/* A wrong legacy key must not consume the frame counter or upload random plaintext. */
	reset();
	struct bdev *d = legacy_device();
	CHECK(d != NULL);
	memset(d->key, 0xaa, 16);
	uint8_t frame[64];
	size_t n = hex2bin(frames[1], frame);
	struct hci_adv adv = { 0 };
	mibeacon(&adv, frame, n);
	CHECK(sent == 0 && d->last_cnt == -1);

	/* v3 Combo capability: object starts after MAC, capability and two Wi-Fi MAC bytes. */
	reset();
	d = legacy_device();
	CHECK(d != NULL);
	uint8_t combo[32] = { 0 };
	size_t off = 0;
	combo[off++] = 0x70;
	combo[off++] = 0x30;
	combo[off++] = 0x34;
	combo[off++] = 0x12;
	combo[off++] = 42;
	for (int i = 5; i >= 0; i--) combo[off++] = d->addr[i];
	combo[off++] = 0x18;
	combo[off++] = 0xaa;
	combo[off++] = 0xbb;
	uint8_t object[] = { 0x01, 0x10, 3, 0, 0xff, 4 };
	memcpy(combo + off, object, sizeof object);
	off += sizeof object;
	mibeacon(&adv, combo, off);
	CHECK(sent == 1 && method_is("_async.ble_event"));
	return 0;
}

static int test_v4_v5_frames(void)
{
	for (unsigned ver = 4; ver <= 5; ver++) {
		reset();
		struct bdev *d = device(18628, 0);
		for (int i = 0; i < 6; i++) d->addr[i] = (uint8_t)(i + 1);
		for (int i = 0; i < 16; i++) d->key[i] = (uint8_t)i;
		d->have_key = 1;
		d->state = S_AUTHED;
		d->expire = time(NULL) + 1800;
		d->last_cnt = -1;
		uint8_t frame[64] = { 0 }, nonce[12] = { 0 }, tag[4], ext[3] = { 0x78, 0x56, 0x34 };
		uint8_t plain[] = { 0x15, 0x4c, 1, 0x10 }, cipher[sizeof plain];
		unsigned fc = ver << 12 | 0x158;
		size_t n = 0;
		frame[n++] = (uint8_t)fc;
		frame[n++] = (uint8_t)(fc >> 8);
		frame[n++] = 0xc4;
		frame[n++] = 0x48;
		frame[n++] = 1;
		for (int i = 5; i >= 0; i--) frame[n++] = d->addr[i];
		memcpy(nonce, frame + 5, 6);
		memcpy(nonce + 6, frame + 2, 3);
		memcpy(nonce + 9, ext, 3);
		CHECK(seal_ccm(d->key, nonce, plain, sizeof plain, cipher, tag) == 0);
		size_t cipher_off = n;
		memcpy(frame + n, cipher, sizeof cipher);
		n += sizeof cipher;
		memcpy(frame + n, ext, 3);
		n += 3;
		memcpy(frame + n, tag, 4);
		n += 4;
		struct hci_adv adv = { 0 };
		mibeacon(&adv, frame, n);
		CHECK(sent == 1 && method_is("_async.ble_event"));
		cJSON *params = cJSON_GetObjectItem(last_msg, "params");
		cJSON *event = cJSON_GetArrayItem(cJSON_GetObjectItem(params, "evt"), 0);
		CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(event, "eid")) == 19477);
		CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(event, "edata")), "10"));
		mibeacon(&adv, frame, n);
		CHECK(sent == 1); /* identical relayed advertisement */
		frame[4] = 0; /* a different, correctly encrypted frame with a lower full counter */
		memcpy(nonce + 6, frame + 2, 3);
		CHECK(seal_ccm(d->key, nonce, plain, sizeof plain, cipher, tag) == 0);
		memcpy(frame + cipher_off, cipher, sizeof cipher);
		memcpy(frame + cipher_off + sizeof cipher + 3, tag, 4);
		mibeacon(&adv, frame, n);
		CHECK(sent == (ver == 5 ? 1 : 2));
	}
	return 0;
}

static int test_spec_pagination(void)
{
	reset();
	prod_need(18628);
	struct prod *p = prod_get(18628);
	CHECK(p && p->state == S_AUTHED);
	CHECK(spec_calls == 2 && spec_offsets[0] == 0 && spec_offsets[1] == 5);
	CHECK(p->np == 3 && p->ne == 3 && p->offset == 6);
	CHECK(p->p[0].delta == 1);
	CHECK(p->e[2].siid == 5 && p->e[2].eiid == 1006);
	return 0;
}

static int test_raw_rules_and_routing(void)
{
	reset();
	struct bdev *d = device(18628, 0);
	uint8_t open[] = { 0x15, 0x4c, 1, 0x10 };
	objects(d, open, sizeof open, 1);
	CHECK(raw_calls == 1 && sent == 1 && method_is("_async.ble_event"));
	cJSON *params = cJSON_GetObjectItem(last_msg, "params");
	cJSON *event = cJSON_GetArrayItem(cJSON_GetObjectItem(params, "evt"), 0);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(event, "eid")) == 19477);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(event, "edata")), "10"));

	uint8_t unknown[] = { 0x34, 0x12, 1, 0 };
	objects(d, unknown, sizeof unknown, 2);
	CHECK(sent == 1); /* known raw rules filter unlisted objects */
	uint8_t closed[] = { 0x15, 0x4c, 1, 0x20 };
	objects(d, closed, sizeof closed, 3);
	CHECK(sent == 2);
	uint8_t unlock[] = { 0x14, 0x4a, 9, 1, 2, 2, 3, 0, 4, 0, 0, 0 };
	objects(d, unlock, sizeof unlock, 4);
	CHECK(sent == 3);
	params = cJSON_GetObjectItem(last_msg, "params");
	event = cJSON_GetArrayItem(cJSON_GetObjectItem(params, "evt"), 0);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(event, "eid")) == 18964);
	CHECK(strlen(cJSON_GetStringValue(cJSON_GetObjectItem(event, "edata"))) == 18);
	return 0;
}

static int report_is(const char *method)
{
	const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(last_report, "method"));
	return s && !strcmp(s, method);
}

/* spec_supported=0 with spec rules: raw for the cloud, decoded for the speaker */
static int test_raw_decoded_locally(void)
{
	reset();
	struct bdev *d = device(18628, 0);
	uint8_t unlock[] = { 0x14, 0x4a, 9, 1, 2, 2, 3, 0, 4, 0, 0, 0 };
	objects(d, unlock, sizeof unlock, 1);	/* the first object after boot is not lost */
	CHECK(sent == 1 && method_is("_async.ble_event") && reported == 1 && report_is("event_occured"));
	cJSON *params = cJSON_GetObjectItem(last_report, "params"), *args = cJSON_GetObjectItem(params, "arguments");
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(params, "did")), "test-device"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(params, "siid")) == 2);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(params, "eiid")) == 1020);
	static const int want[] = { 1, 2, 2, 3, 4 };
	CHECK(cJSON_GetArraySize(args) == 5);
	for (int i = 0; i < 5; i++) {
		CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(args, i), "piid")) == i + 1);
		CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(args, i), "value")) == want[i]);
	}
	uint8_t bell[] = { 0x06, 0x56, 4, 1, 0, 0, 0 };
	objects(d, bell, sizeof bell, 2);
	CHECK(sent == 2 && reported == 2);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(last_report, "params"), "eiid")) == 1006);
	uint8_t door[] = { 0x15, 0x4c, 1, 0x20 };
	objects(d, door, sizeof door, 3);
	CHECK(sent == 3 && reported == 3 && report_is("properties_changed"));
	params = cJSON_GetArrayItem(cJSON_GetObjectItem(last_report, "params"), 0);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(params, "value")) == 32);
	objects(d, door, sizeof door, 4);
	CHECK(sent == 4 && reported == 3);	/* intervals of the raw and the spec rule are separate */
	uint8_t cut[] = { 0x14, 0x4a, 2, 1, 2 };
	objects(d, cut, sizeof cut, 5);
	CHECK(sent == 5 && reported == 3);	/* no partial argument list */

	/* the rules of a cached device are fetched before it is heard */
	reset();
	d = device(18628, 0);
	d->state = S_AUTHED;
	B.ka = time(NULL) + 600;
	beacon_tick();
	beacon_tick();
	CHECK(spec_calls == 2 && prod_get(18628)->state == S_AUTHED);

	/* no rules at all: raw rules decide, nothing is made up */
	reset();
	d = device(0x1234, 0);
	uint8_t old[] = { 0x01, 0x10, 3, 0, 0xff, 4 };
	objects(d, old, sizeof old, 1);
	CHECK(sent == 1 && reported == 0);

	/* spec devices report once, upstream (lx06-miot copies it to subscribers) */
	reset();
	d = device(12505, 1);
	uint8_t event[] = { 0x16, 0x6e, 9, 2, 4, 0, 0, 0, 5, 0, 0, 0 };
	objects(d, event, sizeof event, 1);
	CHECK(sent == 1 && reported == 0);
	return 0;
}

static int test_raw_dedup_and_delta(void)
{
	reset();
	struct bdev *d = device(18628, 0);
	uint8_t battery[] = { 0x03, 0x50, 1, 100 };
	objects(d, battery, sizeof battery, 1);
	CHECK(sent == 1);
	objects(d, battery, sizeof battery, 2);
	CHECK(sent == 1); /* same battery inside intvl */
	battery[3] = 99;
	objects(d, battery, sizeof battery, 3);
	CHECK(sent == 2);

	struct prod *p = prod_get(18628);
	p->nr = 1;
	p->r[0].id = 0x1111;
	p->r[0].intvl = 600;
	p->r[0].delta = 2;
	uint8_t value[] = { 0x11, 0x11, 1, 1 };
	objects(d, value, sizeof value, 4);
	CHECK(sent == 3);
	value[3] = 2;
	objects(d, value, sizeof value, 5);
	CHECK(sent == 3); /* change 1 < delta 2 */
	value[3] = 3;
	objects(d, value, sizeof value, 6);
	CHECK(sent == 4);
	return 0;
}

static int test_spec_event(void)
{
	reset();
	struct bdev *d = device(12505, 1);
	uint8_t event[] = { 0x16, 0x6e, 9, 2, 4, 0, 0, 0, 5, 0, 0, 0 };
	objects(d, event, sizeof event, 7);
	CHECK(spec_calls == 1 && sent == 1 && method_is("event_occured"));
	cJSON *params = cJSON_GetObjectItem(last_msg, "params");
	cJSON *args = cJSON_GetObjectItem(params, "arguments");
	CHECK(cJSON_GetArraySize(args) == 3);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(args, 1), "value")) == 4);
	objects(d, event, sizeof event, 8);
	CHECK(sent == 2); /* intvl=0: a new frame counter is a new event */
	uint8_t short_event[] = { 0x16, 0x6e, 2, 2, 4 };
	objects(d, short_event, sizeof short_event, 9);
	CHECK(sent == 2); /* malformed arguments must not produce a partial event */
	return 0;
}

static int test_spec_delta(void)
{
	reset();
	struct bdev *d = device(12505, 1);
	struct prod *p = prod_get(12505);
	p->state = S_AUTHED;
	p->np = 1;
	p->p[0] = (struct prule){ .siid = 2, .piid = 1042, .type = T_U8, .intvl = 600, .delta = 2 };
	up_property(d, &p->p[0], cJSON_CreateNumber(1), 1);
	CHECK(sent == 1 && method_is("properties_changed"));
	up_property(d, &p->p[0], cJSON_CreateNumber(2), 2);
	CHECK(sent == 1);
	up_property(d, &p->p[0], cJSON_CreateNumber(3), 3);
	CHECK(sent == 2);
	CHECK(!beacon_property(d->did, 2, 1042));
	d->state = S_AUTHED;
	cJSON *sample = beacon_property(d->did, 2, 1042);
	CHECK(sample && cJSON_GetNumberValue(sample) == 3);
	cJSON_Delete(sample);
	CHECK(!beacon_property("other", 2, 1042));
	d->muted = time(NULL) + 60;
	CHECK(!beacon_property(d->did, 2, 1042));
	d->muted = 0;
	d->last[0].t -= 901;
	CHECK(!beacon_property(d->did, 2, 1042));
	return 0;
}

static int test_long_and_malformed_raw(void)
{
	reset();
	struct bdev *d = device(18628, 0);
	uint8_t payload[40];
	for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)i;
	up_raw(d, 0x1234, payload, sizeof payload, 1);
	CHECK(sent == 1);
	cJSON *params = cJSON_GetObjectItem(last_msg, "params");
	cJSON *event = cJSON_GetArrayItem(cJSON_GetObjectItem(params, "evt"), 0);
	const char *hex = cJSON_GetStringValue(cJSON_GetObjectItem(event, "edata"));
	CHECK(hex && strlen(hex) == 80 && !strncmp(hex, "00010203", 8));
	uint8_t truncated[] = { 0x15, 0x4c, 5, 0x10 };
	objects(d, truncated, sizeof truncated, 2);
	CHECK(sent == 1);
	return 0;
}

static int test_no_raw_rules(void)
{
	reset();
	struct bdev *d = device(26126, 0);
	uint8_t object[] = { 1, 0, 1, 0 };
	objects(d, object, sizeof object, 1);
	CHECK(raw_calls == 1 && sent == 0);
	struct prod *p = prod_get(26126);
	CHECK(p && p->raw_loaded && p->nr == 0 && p->rstate == S_AUTHED);
	return 0;
}

int main(void)
{
	struct { const char *name; int (*fn)(void); } tests[] = {
		{ "legacy v2/v3 frames", test_legacy_frames },
		{ "encrypted v4/v5 frames", test_v4_v5_frames },
		{ "spec pagination", test_spec_pagination },
		{ "raw rules and routing", test_raw_rules_and_routing },
		{ "raw objects decoded for the speaker", test_raw_decoded_locally },
		{ "raw dedup and delta", test_raw_dedup_and_delta },
		{ "spec event", test_spec_event },
		{ "spec delta", test_spec_delta },
		{ "long and malformed raw", test_long_and_malformed_raw },
		{ "no raw rules", test_no_raw_rules },
	};
	for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
		if (tests[i].fn()) return 1;
		printf("ok: %s\n", tests[i].name);
	}
	printf("%zu beacon tests passed\n", sizeof tests / sizeof tests[0]);
	return 0;
}
