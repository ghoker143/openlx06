/* lx06-bt tests without a radio: management encoding against a fake kernel controller (switch, pairing
 * window, pairing confirmation, link keys, queued events, unpair), SDP records and continuation, the AVDTP
 * acceptor state machine, and SBC media through the sink into a fake lx06-sound. */
#define _GNU_SOURCE
#define main bt_program_main
#include "../src/avrcp.h"
#include "../src/bt.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

static uint16_t get16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static void set16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void set32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static const uint8_t PHONE[6] = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 };	/* 11:22:33:44:55:66 */

static void reply(int fd, uint16_t op, uint8_t status, const uint8_t *data, size_t dl)
{
	uint8_t r[512];
	set16(r, status ? 2 : 1);
	set16(r + 2, 0);
	set16(r + 4, (uint16_t)(3 + dl));
	set16(r + 6, op);
	r[8] = status;
	if (dl) memcpy(r + 9, data, dl);
	assert(send(fd, r, 9 + dl, 0) == (ssize_t)(9 + dl));
}

/* A small controller with the kernel's settings semantics. fail_at fails that SET_DISCOVERABLE(1) call;
 * SET_DEV_CLASS is preceded by an unrelated DEVICE_CONNECTED event (it must be queued, not lost).
 * Every command's opcode is written to the log pipe for the test to check. */
static void controller(int fd, int fail_at, int log)
{
	uint32_t cur = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR;
	int discover_calls = 0;
	uint8_t c[700], d[400];
	for (;;) {
		ssize_t n = recv(fd, c, sizeof c, 0);
		if (n <= 0) _exit(0);
		assert(n >= 6 && get16(c + 4) == (uint16_t)(n - 6));
		uint16_t op = get16(c), len = get16(c + 4);
		assert(write(log, &op, 2) == 2);
		uint8_t *v = c + 6;
		uint8_t st[4];
		switch (op) {
		case 0x0004:
			memset(d, 0, sizeof d);
			set32(d + 9, 0x1beff | MGMT_SETTING_SECURE_CONN);
			set32(d + 13, cur);
			reply(fd, op, 0, d, 280);
			break;
		case 0x0007:
			assert(len == 1 && v[0] <= 1);
			if (v[0]) cur |= MGMT_SETTING_CONNECTABLE;
			else cur &= ~(MGMT_SETTING_CONNECTABLE | MGMT_SETTING_DISCOVERABLE);
			set32(st, cur);
			reply(fd, op, 0, st, 4);
			break;
		case 0x0006:
			assert(len == 3 && v[0] <= 1 && !get16(v + 1));
			if (v[0] && fail_at && ++discover_calls == fail_at) { reply(fd, op, 3, NULL, 0); break; }
			if (v[0] && !(cur & MGMT_SETTING_CONNECTABLE)) { reply(fd, op, 0x0b, NULL, 0); break; }
			if (v[0]) cur |= MGMT_SETTING_DISCOVERABLE;
			else cur &= ~MGMT_SETTING_DISCOVERABLE;
			set32(st, cur);
			reply(fd, op, 0, st, 4);
			break;
		case 0x0008: case 0x0009: case 0x000b: case 0x002d: {
			uint32_t bit = op == 0x0008 ? MGMT_SETTING_FAST_CONN : op == 0x0009 ? MGMT_SETTING_BONDABLE :
				       op == 0x000b ? MGMT_SETTING_SSP : MGMT_SETTING_SECURE_CONN;
			assert(len == 1 && v[0] <= 1);
			cur = v[0] ? cur | bit : cur & ~bit;
			set32(st, cur);
			reply(fd, op, 0, st, 4);
			break;
		}
		case 0x0018:
			assert(len == 1 && v[0] == 3);
			reply(fd, op, 0, NULL, 0);
			break;
		case 0x000e: {
			assert(len == 2 && v[0] == 0x04 && v[1] == 0x14);
			uint8_t e[6 + 13 + 9] = { 0 };	/* DEVICE_CONNECTED with an EIR complete name */
			set16(e, 0x000b);
			set16(e + 4, 13 + 9);
			memcpy(e + 6, PHONE, 6);
			set16(e + 6 + 11, 9);
			memcpy(e + 6 + 13, "\x08\x09Pixel 9", 9);
			assert(send(fd, e, sizeof e, 0) == (ssize_t)sizeof e);
			uint8_t cls[3] = { 0x14, 0x04, 0x24 };
			reply(fd, op, 0, cls, 3);
			break;
		}
		case 0x000f:
			assert(len == 260 && !strcmp((char *)v, "Test Speaker"));
			reply(fd, op, 0, v, 260);
			break;
		case 0x0010:
			assert(len == 17 && get16(v + 12) == 0x110b && v[16] == 0x24);
			reply(fd, op, 0, d, 3);
			break;
		case 0x0012:
			assert(len >= 3 && v[0] == 0 && len == 3 + get16(v + 1) * 25);
			reply(fd, op, 0, NULL, 0);
			break;
		case 0x001c: case 0x001d: case 0x0014: case 0x001b:
			assert(len >= 7 && !memcmp(v, PHONE, 6) && v[6] == 0);
			reply(fd, op, 0, v, 7);
			break;
		default:
			_exit(2);
		}
	}
}

static int code_of(cJSON *r) { return (int)cJSON_GetNumberValue(cJSON_GetObjectItem(r, "code")); }

static cJSON *status_info(struct bt *b, int connect, int discover)
{
	cJSON *r = status_reply(b), *info;
	assert(code_of(r) == 0);
	info = cJSON_Parse(cJSON_GetStringValue(cJSON_GetObjectItem(r, "info")));
	assert(info);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(info, "role")) == 2);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(info, "connect")) == connect);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(info, "discover")) == discover);
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(info, "enable")), connect && discover ? "true" : "false"));
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(info, "btname")), "Test Speaker"));
	assert(cJSON_IsArray(cJSON_GetObjectItem(info, "devices_list")));
	cJSON_Delete(r);
	return info;
}

static void status_checks(struct bt *b, int connect, int discover) { cJSON_Delete(status_info(b, connect, discover)); }

static int enable(struct bt *b, const char *json)
{
	cJSON *p = cJSON_Parse(json), *r = enable_reply(b, p);
	int c = code_of(r);
	cJSON_Delete(r);
	cJSON_Delete(p);
	return c;
}

/* opcodes the controller saw since the last call */
static int saw(int log, uint16_t op)
{
	uint16_t o;
	int found = 0;
	while (read(log, &o, 2) == 2) found |= o == op;
	return found;
}

static void mgmt_tests(const char *dir)
{
	FILE *f = fopen("bt.conf", "w");
	assert(f);
	fprintf(f, "bt.state_file = %s/bt.state\nbt.name = Test Speaker\nbt.socket = %s/none\n"
		   "bt.devices_file = %s/bt/devices\nbt.audio = 0\nbt.fast_inquiry = 0\n", dir, dir, dir);
	fclose(f);
	struct config *cfg = config_load("bt.conf");
	int sv[2], lp[2];
	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) && !pipe2(lp, O_NONBLOCK));
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) { close(sv[0]); close(lp[0]); controller(sv[1], 4, lp[1]); }
	close(sv[1]);
	close(lp[1]);
	static struct bt b;
	bt_init(&b, cfg);
	b.m.fd = sv[0];
	b.m.on_event = on_mgmt;
	b.m.ctx = &b;
	assert(!mgmt_read_info(&b.m));
	assert(b.m.index == 0 && (b.m.supported & MGMT_SETTING_SSP));
	b.mgmt_ready = 1;
	controller_setup(&b);
	assert(b.m.current & MGMT_SETTING_SSP && b.m.current & MGMT_SETTING_SECURE_CONN);
	assert(!(b.m.current & MGMT_SETTING_BONDABLE) && (b.m.current & MGMT_SETTING_FAST_CONN));
	/* the DEVICE_CONNECTED that arrived during SET_DEV_CLASS was queued, then delivered */
	assert(mgmt_pending(&b.m) && b.nlink == 0);
	mgmt_handle(&b.m);
	assert(!mgmt_pending(&b.m) && b.nlink == 1 && !strcmp(b.link[0].name, "Pixel 9"));
	saw(lp[0], 0);
	status_checks(&b, 0, 0);

	/* pairing request while switched off and unknown: refused */
	uint8_t req[12] = { 0 };
	memcpy(req, PHONE, 6);
	req[7] = 1;
	on_mgmt(&b, MGMT_EV_USER_CONFIRM_REQUEST, req, sizeof req);
	assert(saw(lp[0], 0x001d));

	/* App main switch on (the observed request): connectable only; unknown phones still cannot pair */
	assert(enable(&b, "{\"connect\":1,\"discover\":0,\"btmode\":\"classic\"}") == 0);
	status_checks(&b, 1, 0);
	assert(!b.pair_until && !(b.m.current & MGMT_SETTING_BONDABLE));
	on_mgmt(&b, MGMT_EV_USER_CONFIRM_REQUEST, req, sizeof req);
	assert(saw(lp[0], 0x001d));

	/* sub-switch "allow discovery": discoverable + bondable until switched off, both persisted */
	assert(enable(&b, "{\"connect\":1,\"discover\":1,\"btmode\":\"classic\"}") == 0);	/* 1st */
	status_checks(&b, 1, 1);
	assert(!b.pair_until && b.discover && (b.m.current & MGMT_SETTING_BONDABLE));
	struct config *st = config_load("bt.state");
	assert(config_int(st, "enabled", 0) == 1 && config_int(st, "discover", 0) == 1);
	config_free(st);

	/* discoverable: confirm, then the new key is stored and discovery stays on */
	on_mgmt(&b, MGMT_EV_USER_CONFIRM_REQUEST, req, sizeof req);
	assert(saw(lp[0], 0x001c));
	uint8_t key[26] = { 1 };
	memcpy(key + 1, PHONE, 6);
	key[8] = 4;	/* unauthenticated P-192 */
	for (int i = 0; i < 16; i++) key[9 + i] = (uint8_t)(0xa0 + i);
	on_mgmt(&b, MGMT_EV_NEW_LINK_KEY, key, sizeof key);
	assert(b.ndev == 1 && (b.m.current & MGMT_SETTING_DISCOVERABLE));
	struct stat sb;
	assert(!stat("bt", &sb) && (sb.st_mode & 0777) == 0700 && !stat("bt/devices", &sb) && (sb.st_mode & 0777) == 0600);
	struct bt_dev back[BT_MAX_DEVICES];
	assert(keys_load("bt/devices", back, BT_MAX_DEVICES) == 1 && !memcmp(back[0].key, key + 9, 16) &&
	       back[0].key_type == 4 && !strcmp(back[0].name, "Pixel 9"));

	/* sub-switch off: hidden again, main switch stays on */
	assert(enable(&b, "{\"connect\":1,\"discover\":0}") == 0);
	assert(!b.discover && !(b.m.current & (MGMT_SETTING_DISCOVERABLE | MGMT_SETTING_BONDABLE)));
	cJSON *info = status_info(&b, 1, 0);
	cJSON *d0 = cJSON_GetArrayItem(cJSON_GetObjectItem(info, "devices_list"), 0);
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d0, "bdaddr")), "11:22:33:44:55:66"));
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d0, "connect")), "true"));
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d0, "name")), "Pixel 9"));
	cJSON_Delete(info);
	st = config_load("bt.state");
	assert(config_int(st, "enabled", 0) == 1 && config_int(st, "discover", 1) == 0);
	config_free(st);

	/* a paired phone re-pairs while hidden; disconnect marks it so */
	on_mgmt(&b, MGMT_EV_USER_CONFIRM_REQUEST, req, sizeof req);
	assert(saw(lp[0], 0x001c));
	uint8_t disc[8] = { 0 };
	memcpy(disc, PHONE, 6);
	disc[7] = 3;
	on_mgmt(&b, MGMT_EV_DEVICE_DISCONNECTED, disc, sizeof disc);
	assert(b.nlink == 0);

	/* action open: a timed window that closes on a new key */
	assert(enable(&b, "{\"action\":\"open\"}") == 0);	/* 2nd */
	assert(b.pair_until && !b.discover && (b.m.current & MGMT_SETTING_DISCOVERABLE));
	on_mgmt(&b, MGMT_EV_NEW_LINK_KEY, key, sizeof key);
	assert(b.ndev == 1 && !b.pair_until && !(b.m.current & (MGMT_SETTING_DISCOVERABLE | MGMT_SETTING_BONDABLE)));

	/* main switch off clears discovery too; then a failing discoverable (4th call) rolls everything back */
	assert(enable(&b, "{\"connect\":1,\"discover\":1}") == 0);	/* 3rd */
	assert(enable(&b, "{\"connect\":0}") == 0);
	status_checks(&b, 0, 0);
	assert(!b.discover);
	assert(enable(&b, "{\"connect\":1,\"discover\":1}") == 1);	/* 4th fails */
	status_checks(&b, 0, 0);
	assert(!b.pair_until && !b.discover);
	st = config_load("bt.state");
	assert(config_int(st, "enabled", 1) == 0 && config_int(st, "discover", 1) == 0);
	config_free(st);

	/* action open/close and invalid requests */
	assert(enable(&b, "{\"action\":\"open\",\"btmode\":\"classic\"}") == 0);
	status_checks(&b, 1, 1);
	assert(enable(&b, "{\"action\":\"close\"}") == 0);
	status_checks(&b, 0, 0);
	assert(enable(&b, "{\"btmode\":\"ble\",\"connect\":1}") == 1);
	assert(enable(&b, "{\"action\":\"toggle\"}") == 1);

	/* App unpair forgets the phone here and in the kernel */
	saw(lp[0], 0);
	cJSON *p = cJSON_Parse("{\"mac\":\"11:22:33:44:55:66\"}"), *r = device_reply(&b, p, 1);	/* the app's request */
	assert(code_of(r) == 0 && b.ndev == 0 && saw(lp[0], 0x001b));
	assert(keys_load("bt/devices", back, BT_MAX_DEVICES) == 0);
	/* the App's disconnect {}: drops whatever is connected */
	cJSON *dp = cJSON_Parse("{}"), *dr = device_reply(&b, dp, 0);
	assert(code_of(dr) == 0 && b.sig < 0 && b.dial < 0);
	cJSON_Delete(dr);
	dr = device_reply(&b, dp, 1);	/* unpair still needs an address */
	assert(code_of(dr) == 1);
	cJSON_Delete(dr);
	cJSON_Delete(dp);
	/* connect: only paired phones (this one was just forgotten), and a valid mac */
	cJSON *cr = connect_reply(&b, p);
	assert(code_of(cr) == 1 && b.dial < 0);
	cJSON_Delete(cr);
	cJSON_Delete(r);
	r = device_reply(&b, p, 1);
	assert(code_of(r) == 1);
	cJSON_Delete(r);
	cJSON_Delete(p);

	close(sv[0]);
	int status = 0;
	assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	close(lp[0]);
	config_free(cfg);
	unlink("bt.conf"); unlink("bt.state"); unlink("bt/devices"); rmdir("bt");
}

/* ---------- keys ---------- */

static void keys_tests(void)
{
	struct bt_dev d[BT_MAX_DEVICES];
	int n = 0;
	for (int i = 0; i < 10; i++) {
		struct bt_dev x = { .addr = { (uint8_t)i, 1, 2, 3, 4, 5 }, .key_type = 5 };
		snprintf(x.name, sizeof x.name, "phone %d\nx", i);
		n = keys_put(d, n, &x);
	}
	assert(n == BT_MAX_DEVICES && d[0].addr[0] == 9 && d[7].addr[0] == 2);	/* 0 and 1 forgotten */
	assert(!keys_save("devs", d, n));
	struct bt_dev e[BT_MAX_DEVICES];
	assert(keys_load("devs", e, BT_MAX_DEVICES) == n && !strcmp(e[0].name, "phone 9 x") && e[0].key_type == 5);
	FILE *f = fopen("devs", "a");
	fputs("garbage line\nAA:BB:CC:DD:EE:FF 4 0 00112233\n", f);
	fclose(f);
	assert(keys_load("devs", e, BT_MAX_DEVICES) == n);
	uint8_t a[6];
	char s[18];
	assert(!bt_addr_parse("11:22:33:44:55:66", a) && !memcmp(a, PHONE, 6));
	bt_addr_str(a, s);
	assert(!strcmp(s, "11:22:33:44:55:66"));
	assert(bt_addr_parse("11:22:33:44:55", a) && bt_addr_parse("11:22:33:44:55:66:77", a));
	unlink("devs");
}

/* ---------- SDP ---------- */

static size_t sdp_req(uint8_t *q, uint8_t pdu, uint16_t tid, const uint8_t *body, size_t n)
{
	q[0] = pdu; q[1] = (uint8_t)(tid >> 8); q[2] = (uint8_t)tid; q[3] = (uint8_t)(n >> 8); q[4] = (uint8_t)n;
	memcpy(q + 5, body, n);
	return 5 + n;
}

static int contains(const uint8_t *h, size_t n, const uint8_t *x, size_t k)
{
	for (size_t i = 0; i + k <= n; i++)
		if (!memcmp(h + i, x, k)) return 1;
	return 0;
}

static void sdp_tests(void)
{
	uint8_t q[128], r[1024], all[2048];
	sdp_init(SDP_REC_A2DP_SINK | SDP_REC_AVRCP);

	/* ServiceSearch AudioSink (16-bit) -> the A2DP record */
	const uint8_t s1[] = { 0x35, 3, 0x19, 0x11, 0x0b, 0x00, 0x10, 0x00 };
	size_t n = sdp_handle(q, sdp_req(q, 0x02, 7, s1, sizeof s1), r, sizeof r, 672);
	assert(n == 5 + 4 + 4 + 1 && r[0] == 0x03 && r[2] == 7 && r[6] == 1 && r[8] == 1);
	assert(r[9] == 0x00 && r[10] == 0x01 && r[11] == 0x00 && r[12] == 0x01);
	/* the same as a 128-bit base UUID; PublicBrowseRoot matches all three records */
	const uint8_t s2[] = { 0x35, 17, 0x1c, 0, 0, 0x11, 0x0b, 0, 0, 0x10, 0, 0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb, 0, 9, 0 };
	n = sdp_handle(q, sdp_req(q, 0x02, 8, s2, sizeof s2), r, sizeof r, 672);
	assert(r[0] == 0x03 && r[8] == 1);
	const uint8_t s3[] = { 0x35, 3, 0x19, 0x10, 0x02, 0x00, 0x10, 0x00 };
	n = sdp_handle(q, sdp_req(q, 0x02, 9, s3, sizeof s3), r, sizeof r, 672);
	assert(r[0] == 0x03 && r[8] == 3);
	const uint8_t s4[] = { 0x35, 3, 0x19, 0x11, 0x1f, 0x00, 0x10, 0x00 };	/* HFP: none */
	n = sdp_handle(q, sdp_req(q, 0x02, 10, s4, sizeof s4), r, sizeof r, 672);
	assert(r[0] == 0x03 && r[8] == 0);

	/* ServiceSearchAttribute AudioSink, all attributes, 32 bytes per response: continuation */
	size_t got = 0;
	uint8_t cont[3] = { 0 };
	for (int round = 0; round < 40; round++) {
		uint8_t body[32] = { 0x35, 3, 0x19, 0x11, 0x0b, 0x00, 32, 0x35, 5, 0x0a, 0x00, 0x00, 0xff, 0xff };
		size_t bl = 14;
		body[bl++] = cont[0];
		if (cont[0]) { body[bl++] = cont[1]; body[bl++] = cont[2]; }
		n = sdp_handle(q, sdp_req(q, 0x06, (uint16_t)round, body, bl), r, sizeof r, 672);
		assert(r[0] == 0x07);
		size_t c = (size_t)(r[5] << 8 | r[6]);
		assert(c <= 32 && n == 7 + c + 1 + r[7 + c]);
		memcpy(all + got, r + 7, c);
		got += c;
		memcpy(cont, r + 7 + c, 3);
		if (!cont[0]) break;
	}
	assert(!cont[0] && all[0] == 0x36 && (size_t)(all[1] << 8 | all[2]) == got - 3);
	const uint8_t psm[] = { 0x19, 0x01, 0x00, 0x09, 0x00, 0x19 };		/* L2CAP, PSM 25 */
	const uint8_t prof[] = { 0x19, 0x11, 0x0d, 0x09, 0x01, 0x03 };		/* A2DP 1.3 */
	const uint8_t feat[] = { 0x09, 0x03, 0x11, 0x09, 0x00, 0x02 };		/* features: speaker */
	assert(contains(all, got, psm, sizeof psm) && contains(all, got, prof, sizeof prof) &&
	       contains(all, got, feat, sizeof feat));
	/* MTU bounds the response even with a large maximum byte count */
	uint8_t big[] = { 0x35, 3, 0x19, 0x10, 0x02, 0xff, 0xff, 0x35, 5, 0x0a, 0x00, 0x00, 0xff, 0xff, 0 };
	n = sdp_handle(q, sdp_req(q, 0x06, 1, big, sizeof big), r, sizeof r, 48);
	assert(n <= 48 && r[0] == 0x07 && r[n - 3] == 2);

	/* ServiceAttribute by handle: the AVRCP Target's features (category 2) */
	const uint8_t a1[] = { 0x00, 0x01, 0x00, 0x02, 0x01, 0x00, 0x35, 3, 0x09, 0x03, 0x11, 0 };
	n = sdp_handle(q, sdp_req(q, 0x04, 2, a1, sizeof a1), r, sizeof r, 672);
	const uint8_t want[] = { 0x36, 0x00, 0x06, 0x09, 0x03, 0x11, 0x09, 0x00, 0x02 };
	assert(r[0] == 0x05 && r[6] == sizeof want && !memcmp(r + 7, want, sizeof want) && r[7 + sizeof want] == 0);

	/* errors: unknown handle, bad length, bad continuation, unknown PDU */
	const uint8_t a2[] = { 0x00, 0x09, 0x00, 0x09, 0x01, 0x00, 0x35, 3, 0x09, 0x00, 0x00, 0 };
	n = sdp_handle(q, sdp_req(q, 0x04, 3, a2, sizeof a2), r, sizeof r, 672);
	assert(n == 7 && r[0] == 0x01 && r[6] == 0x02);
	n = sdp_handle(q, sdp_req(q, 0x04, 4, a2, sizeof a2) - 1, r, sizeof r, 672);
	assert(n == 7 && r[0] == 0x01 && r[6] == 0x04);
	uint8_t bc[] = { 0x35, 3, 0x19, 0x11, 0x0b, 0x00, 32, 0x35, 5, 0x0a, 0x00, 0x00, 0xff, 0xff, 2, 0x7f, 0xff };
	n = sdp_handle(q, sdp_req(q, 0x06, 5, bc, sizeof bc), r, sizeof r, 672);
	assert(r[0] == 0x01 && r[6] == 0x05);
	n = sdp_handle(q, sdp_req(q, 0x42, 6, bc, 3), r, sizeof r, 672);
	assert(r[0] == 0x01 && r[6] == 0x03);
	assert(sdp_handle(q, 3, r, sizeof r, 672) == 0);
}

/* ---------- AVRCP ---------- */

static void avrcp_tests(void)
{
	struct avrcp a;
	uint8_t out[AVRCP_MAX], q[128], r[256];
	avrcp_reset(&a);

	/* only the controller is offered: the phone finds no target to send its volume to */
	const uint8_t ct[] = { 0x35, 3, 0x19, 0x11, 0x0e, 0x00, 0x10, 0x00 }, tg[] = { 0x35, 3, 0x19, 0x11, 0x0c, 0x00, 0x10, 0x00 };
	sdp_init(SDP_REC_A2DP_SINK | SDP_REC_AVRCP_CT);
	sdp_handle(q, sdp_req(q, 0x02, 1, ct, sizeof ct), r, sizeof r, 672);
	assert(r[0] == 0x03 && r[8] == 1);
	sdp_handle(q, sdp_req(q, 0x02, 1, tg, sizeof tg), r, sizeof r, 672);
	assert(r[0] == 0x03 && r[8] == 0);

	const uint8_t watch[] = { 0x00, 0x11, 0x0e, 0x03, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0, 0, 5, 1, 0, 0, 0, 0 };
	assert(avrcp_watch(&a, out) == sizeof watch && !memcmp(out, watch, sizeof watch));
	const uint8_t down[] = { 0x10, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0x46, 0 }, up[] = { 0x20, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0xc6, 0 };
	assert(avrcp_key(&a, AVRCP_PAUSE, 1, out) == sizeof down && !memcmp(out, down, sizeof down));
	assert(avrcp_key(&a, AVRCP_PAUSE, 0, out) == sizeof up && !memcmp(out, up, sizeof up));

	/* the first answer tells the state, later ones a change; each change is registered for again */
	uint8_t st[] = { 0x02, 0x11, 0x0e, 0x0f, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0, 0, 2, 1, AVRCP_PLAYING };
	assert(!avrcp_packet(&a, st, sizeof st, out) && a.status == AVRCP_PLAYING && !a.began);
	st[3] = 0x0d;
	st[14] = AVRCP_PAUSED;
	assert(avrcp_packet(&a, st, sizeof st, out) == sizeof watch && out[0] == 0x30 && !memcmp(out + 1, watch + 1, sizeof watch - 1));
	assert(a.status == AVRCP_PAUSED && !a.began);
	st[14] = AVRCP_PLAYING;
	assert(avrcp_packet(&a, st, sizeof st, out) && a.status == AVRCP_PLAYING && a.began);
	st[3] = 0x08;		/* no such notification; and rubbish */
	st[14] = AVRCP_PAUSED;
	assert(!avrcp_packet(&a, st, sizeof st, out) && a.status == AVRCP_PLAYING);
	st[3] = 0x0d;
	for (size_t n = 0; n < sizeof st; n++) assert(!avrcp_packet(&a, st, n, out));
	assert(a.status == AVRCP_PLAYING);

	/* what the phone may ask */
	const uint8_t unit[] = { 0x50, 0x11, 0x0e, 0x01, 0xff, 0x30, 0xff, 0xff, 0xff, 0xff, 0xff };
	const uint8_t unit_r[] = { 0x52, 0x11, 0x0e, 0x0c, 0xff, 0x30, 0x07, 0x48, 0x00, 0x19, 0x58 };
	assert(avrcp_packet(&a, unit, sizeof unit, out) == sizeof unit_r && !memcmp(out, unit_r, sizeof unit_r));
	const uint8_t volume[] = { 0x60, 0x11, 0x0e, 0x00, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0, 0, 1, 0x40 };
	assert(avrcp_packet(&a, volume, sizeof volume, out) == sizeof volume && out[0] == 0x62 && out[3] == 0x08);
	const uint8_t other[] = { 0x70, 0x11, 0x0f, 0x00, 0x48, 0x00 };
	assert(avrcp_packet(&a, other, sizeof other, out) == 3 && out[0] == 0x73 && out[2] == 0x0f);
	uint8_t big[200] = { 0x00, 0x11, 0x0e };
	assert(avrcp_packet(&a, big, sizeof big, out) == AVRCP_MAX);
}

/* ---------- AVDTP ---------- */

static size_t sig(struct avdtp *a, uint8_t label, uint8_t id, const uint8_t *body, size_t n, uint8_t *out)
{
	uint8_t in[64] = { (uint8_t)(label << 4), id };
	if (n) memcpy(in + 2, body, n);
	return avdtp_signal(a, in, n + 2, out, 256);
}

static const uint8_t SBC_CONF[] = { 0x04, 0x04, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 2, 53 };

static void avdtp_tests(void)
{
	struct avdtp a;
	avdtp_reset(&a);
	uint8_t o[256], seid = 1 << 2;
	size_t n = sig(&a, 1, 0x01, NULL, 0, o);
	assert(n == 6 && o[0] == 0x12 && o[1] == 0x01 && o[2] == 0x04 && o[3] == 0x08 && o[4] == 0x08 && o[5] == 0x08);
	n = sig(&a, 2, 0x0c, &seid, 1, o);
	const uint8_t caps[] = { 0x01, 0, 0x07, 6, 0x00, 0x00, 0xff, 0xff, 2, 53 };
	assert(n == 2 + sizeof caps && o[0] == 0x22 && !memcmp(o + 2, caps, sizeof caps));
	/* AAC: MPEG-2/4 LC, 44.1/48 kHz, mono/stereo, VBR, 320 kbit/s */
	uint8_t aseid = 2 << 2;
	n = sig(&a, 2, 0x02, &aseid, 1, o);
	const uint8_t acaps[] = { 0x01, 0, 0x07, 8, 0x00, 0x02, 0xc0, 0x01, 0x8c, 0x84, 0xe2, 0x00 };
	assert(n == 2 + sizeof acaps && !memcmp(o + 2, acaps, sizeof acaps));
	uint8_t bad = 3 << 2;
	n = sig(&a, 3, 0x02, &bad, 1, o);
	assert(n == 3 && (o[0] & 3) == 3 && o[2] == 0x12);

	/* START before configuration: bad state, naming the SEID */
	n = sig(&a, 4, 0x07, &seid, 1, o);
	assert(n == 4 && (o[0] & 3) == 3 && o[2] == 0x04 && o[3] == 0x31);

	/* two sampling frequencies: invalid */
	uint8_t c[16];
	memcpy(c, SBC_CONF, sizeof SBC_CONF);
	c[8] = 0x31;
	n = sig(&a, 5, 0x03, c, sizeof SBC_CONF, o);
	assert(n == 4 && (o[0] & 3) == 3 && o[2] == 0x07 && o[3] == 0xc3 && a.state == AVDTP_IDLE);
	c[8] = 0x21; c[7] = 0x02;	/* AAC on the SBC end point: not supported */
	n = sig(&a, 5, 0x03, c, sizeof SBC_CONF, o);
	assert(o[2] == 0x07 && o[3] == 0xc2);
	/* AAC end point: two object types, 96 kHz, two channel bits are refused */
	uint8_t ac[14] = { 2 << 2, 1 << 2, 0x01, 0x00, 0x07, 0x08, 0x00, 0x02, 0x80, 0x01, 0x04, 0x84, 0xe2, 0x00 };
	ac[8] = 0xc0;
	n = sig(&a, 5, 0x03, ac, sizeof ac, o);
	assert((o[0] & 3) == 3 && o[3] == 0xd6);
	ac[8] = 0x20;			/* AAC LTP */
	n = sig(&a, 5, 0x03, ac, sizeof ac, o);
	assert(o[3] == 0xd7);
	ac[8] = 0x80; ac[9] = 0x00; ac[10] = 0x14;	/* 96 kHz */
	n = sig(&a, 5, 0x03, ac, sizeof ac, o);
	assert(o[3] == 0xc4);
	ac[9] = 0x01; ac[10] = 0x0c;
	n = sig(&a, 5, 0x03, ac, sizeof ac, o);
	assert(o[3] == 0xd8 && a.state == AVDTP_IDLE);
	/* MPEG-2 AAC LC 44.1 kHz stereo VBR 320k (what Android sends), then read back and released */
	ac[10] = 0x04;
	n = sig(&a, 5, 0x03, ac, sizeof ac, o);
	assert(n == 2 && (o[0] & 3) == 2 && a.state == AVDTP_CONFIGURED && a.codec == 0x02 && a.seid == 2);
	assert(a.aac.object == 0x80 && a.aac.rate == 44100 && a.aac.channels == 2 && a.aac.vbr && a.aac.bitrate == 320000);
	n = sig(&a, 5, 0x04, &aseid, 1, o);
	assert(n == 14 && !memcmp(o + 6, ac + 6, 8));
	n = sig(&a, 5, 0x04, &seid, 1, o);	/* the SBC end point is not configured */
	assert((o[0] & 3) == 3 && o[2] == 0x14);
	n = sig(&a, 5, 0x06, &seid, 1, o);	/* nor can it be opened */
	assert((o[0] & 3) == 3 && o[2] == 0x31 && a.state == AVDTP_CONFIGURED);
	n = sig(&a, 5, 0x0a, &aseid, 1, o);
	assert((o[0] & 3) == 2 && a.state == AVDTP_IDLE);
	a.ev_close = 0;
	/* SBC only: the AAC end point disappears */
	avdtp_offer_aac(0);
	n = sig(&a, 5, 0x01, NULL, 0, o);
	assert(n == 4);
	n = sig(&a, 5, 0x02, &aseid, 1, o);
	assert((o[0] & 3) == 3 && o[2] == 0x12);
	avdtp_offer_aac(1);
	c[7] = 0x00; c[11] = 1;		/* max < min bitpool */
	n = sig(&a, 5, 0x03, c, sizeof SBC_CONF, o);
	assert(o[3] == 0xcb);

	/* 44.1 kHz joint stereo, 16 blocks, 8 subbands, loudness, bitpool 2..53 */
	n = sig(&a, 6, 0x03, SBC_CONF, sizeof SBC_CONF, o);
	assert(n == 2 && o[0] == 0x62 && a.state == AVDTP_CONFIGURED && a.int_seid == 1);
	assert(avdtp_rate(&a.conf) == 44100 && avdtp_channels(&a.conf) == 2 && a.conf.max_bitpool == 53);
	n = sig(&a, 7, 0x03, SBC_CONF, sizeof SBC_CONF, o);
	assert((o[0] & 3) == 3 && o[3] == 0x13);	/* in use */
	n = sig(&a, 7, 0x01, NULL, 0, o);
	assert(o[2] == 0x06 && o[4] == 0x0a);		/* DISCOVER shows them in use (one stream) */
	n = sig(&a, 8, 0x04, &seid, 1, o);
	assert(n == 12 && o[8] == 0x21 && o[9] == 0x15);

	n = sig(&a, 9, 0x06, &seid, 1, o);
	assert(n == 2 && (o[0] & 3) == 2 && a.state == AVDTP_OPEN && a.ev_open);
	n = sig(&a, 10, 0x07, &seid, 1, o);
	assert((o[0] & 3) == 2 && a.state == AVDTP_STREAMING && a.ev_start);
	n = sig(&a, 11, 0x07, &seid, 1, o);
	assert((o[0] & 3) == 3 && o[3] == 0x31);
	n = sig(&a, 12, 0x09, &seid, 1, o);
	assert((o[0] & 3) == 2 && a.state == AVDTP_OPEN && a.ev_suspend);
	uint8_t rc[] = { 1 << 2, 0x07, 0x06, 0x00, 0x00, 0x11, 0x15, 2, 35 };	/* RECONFIGURE to 48 kHz */
	n = sig(&a, 12, 0x05, rc, sizeof rc, o);
	assert((o[0] & 3) == 2 && avdtp_rate(&a.conf) == 48000);
	uint8_t delay[] = { 1 << 2, 0x05, 0xdc };
	n = sig(&a, 13, 0x0d, delay, sizeof delay, o);
	assert((o[0] & 3) == 2);
	n = sig(&a, 13, 0x0b, &seid, 1, o);
	assert((o[0] & 3) == 3 && o[2] == 0x19);
	n = sig(&a, 14, 0x3e, &seid, 1, o);
	assert(n == 2 && (o[0] & 3) == 1 && o[1] == 0x3e);
	n = sig(&a, 15, 0x08, &seid, 1, o);
	assert((o[0] & 3) == 2 && a.state == AVDTP_IDLE && a.ev_close);
	a.ev_close = 0;
	n = sig(&a, 15, 0x08, &seid, 1, o);
	assert((o[0] & 3) == 3 && o[2] == 0x31);
	n = sig(&a, 1, 0x0a, &seid, 1, o);
	assert((o[0] & 3) == 2 && a.state == AVDTP_IDLE);
	/* responses and fragments are ignored */
	uint8_t rsp[2] = { 0x12, 0x01 }, frag[3] = { 0x14, 1, 0x01 };
	assert(!avdtp_signal(&a, rsp, 2, o, 256) && !avdtp_signal(&a, frag, 3, o, 256));
	(void)n;
}

/* ---------- media: SBC through the sink into a fake lx06-sound ---------- */

static void media_tests(void)
{
	int srv = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "sound.sock");
	assert(srv >= 0 && !bind(srv, (struct sockaddr *)&a, sizeof a) && !listen(srv, 1));

	struct avdtp av;
	avdtp_reset(&av);
	uint8_t o[256];
	assert(sig(&av, 6, 0x03, SBC_CONF, sizeof SBC_CONF, o) == 2);
	struct a2dp s;
	a2dp_init(&s);
	assert(!a2dp_start(&s, "sound.sock", &av));
	int c = accept(srv, NULL, NULL);
	assert(c >= 0);
	static char buf[65536];
	ssize_t n = recv(c, buf, sizeof buf, 0);
	buf[n] = 0;
	assert(n > 1 && buf[0] == 'H' && strstr(buf, "\"live\":true") && strstr(buf, "bluetooth"));
	n = recv(c, buf, sizeof buf, 0);
	assert(n == 6 && buf[0] == 'F' && get16((uint8_t *)buf + 1) == 44100 && buf[5] == 2);

	/* the phone's encoder: same parameters, 5 frames of a square wave per RTP packet */
	sbc_t enc;
	assert(!sbc_init(&enc, 0));
	enc.frequency = SBC_FREQ_44100;
	enc.mode = SBC_MODE_JOINT_STEREO;
	enc.blocks = SBC_BLK_16;
	enc.subbands = SBC_SB_8;
	enc.allocation = SBC_AM_LOUDNESS;
	enc.bitpool = 53;
	enc.endian = SBC_LE;
	int16_t pcm[128 * 2];
	for (int i = 0; i < 128; i++) pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(8000 * ((i / 16) % 2 ? 1 : -1));
	for (int pkt = 0; pkt < 3; pkt++) {
		uint8_t rtp[1024] = { 0x80, 0x60, 0, (uint8_t)(pkt == 2 ? 9 : pkt), 0, 0, 0, 0, 0, 0, 0, 1, 5 };
		size_t k = 13;
		for (int f = 0; f < 5; f++) {
			ssize_t w = 0;
			assert(sbc_encode(&enc, pcm, sizeof pcm, rtp + k, sizeof rtp - k, &w) == sizeof pcm && w > 0);
			k += (size_t)w;
		}
		a2dp_packet(&s, rtp, k);
		n = recv(c, buf, sizeof buf, 0);
		assert(n == 1 + 5 * 128 * 2 * 2 && buf[0] == 'P');
	}
	assert(s.frames == 15 && s.lost == 7);
	/* bad packets are dropped: not RTP v2, fragmented SBC, too short */
	uint8_t junk[20] = { 0x40 };
	a2dp_packet(&s, junk, sizeof junk);
	junk[0] = 0x80; junk[12] = 0x85;
	a2dp_packet(&s, junk, sizeof junk);
	a2dp_packet(&s, junk, 5);
	assert(s.dropped == 3);
	a2dp_stop(&s);
	n = recv(c, buf, sizeof buf, 0);
	assert(n == 1 && buf[0] == 'S');
	assert(recv(c, buf, sizeof buf, 0) == 0);
	sbc_finish(&enc);
	close(c);
	close(srv);
	unlink("sound.sock");
	/* without lx06-sound the stream starts silently */
	assert(a2dp_start(&s, "none.sock", &av) == -1 && s.sound < 0);
	a2dp_packet(&s, junk, sizeof junk);
	a2dp_stop(&s);
}

/* ---------- media: AAC (LATM, as phones send it) through the sink ---------- */

#include <fdk-aac/aacenc_lib.h>

static void aac_media_tests(void)
{
	int srv = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "sound.sock");
	assert(srv >= 0 && !bind(srv, (struct sockaddr *)&a, sizeof a) && !listen(srv, 1));

	struct avdtp av;
	avdtp_reset(&av);
	uint8_t o[256];
	const uint8_t ac[] = { 2 << 2, 1 << 2, 0x01, 0x00, 0x07, 0x08, 0x00, 0x02, 0x80, 0x00, 0x84, 0x84, 0xe2, 0x00 };
	assert(sig(&av, 6, 0x03, ac, sizeof ac, o) == 2 && av.aac.rate == 48000);
	struct a2dp s;
	a2dp_init(&s);
	assert(!a2dp_start(&s, "sound.sock", &av));
	int c = accept(srv, NULL, NULL);
	assert(c >= 0);
	static char buf[65536];
	ssize_t n = recv(c, buf, sizeof buf, 0);
	assert(n > 1 && buf[0] == 'H');
	n = recv(c, buf, sizeof buf, 0);
	assert(n == 6 && buf[0] == 'F' && get16((uint8_t *)buf + 1) == (48000 & 0xffff) && buf[5] == 2);

	/* the phone's encoder: AAC LC 48 kHz stereo 256 kbit/s in LATM with in-band config */
	HANDLE_AACENCODER enc;
	assert(aacEncOpen(&enc, 0, 2) == AACENC_OK);
	assert(!aacEncoder_SetParam(enc, AACENC_AOT, AOT_AAC_LC) && !aacEncoder_SetParam(enc, AACENC_SAMPLERATE, 48000) &&
	       !aacEncoder_SetParam(enc, AACENC_CHANNELMODE, MODE_2) && !aacEncoder_SetParam(enc, AACENC_BITRATE, 256000) &&
	       !aacEncoder_SetParam(enc, AACENC_TRANSMUX, TT_MP4_LATM_MCP1) && aacEncEncode(enc, NULL, NULL, NULL, NULL) == AACENC_OK);
	static int16_t pcm[1024 * 2];
	for (int i = 0; i < 1024; i++) pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(8000 * ((i / 24) % 2 ? 1 : -1));
	int pcm_frames = 0, sent = 0;
	for (int pkt = 0; pkt < 12; pkt++) {
		uint8_t rtp[2048] = { 0x80, 0x60, 0, (uint8_t)(pkt < 10 ? pkt : pkt + 3) };
		void *ib = pcm, *ob = rtp + 12;
		INT isz = sizeof pcm, ist = 2, iid = IN_AUDIO_DATA, osz = sizeof rtp - 12, ost = 1, oid = OUT_BITSTREAM_DATA;
		AACENC_BufDesc in = { 1, &ib, &iid, &isz, &ist }, out = { 1, &ob, &oid, &osz, &ost };
		AACENC_InArgs ia = { .numInSamples = 1024 * 2 };
		AACENC_OutArgs oa = { 0 };
		assert(aacEncEncode(enc, &in, &out, &ia, &oa) == AACENC_OK);
		if (!oa.numOutBytes) continue;	/* encoder delay */
		a2dp_packet(&s, rtp, 12 + (size_t)oa.numOutBytes);
		sent++;
		while ((n = recv(c, buf, sizeof buf, MSG_DONTWAIT)) > 0) {
			assert(buf[0] == 'P' && n == 1 + 1024 * 2 * 2);
			pcm_frames++;
		}
	}
	assert(sent >= 8 && pcm_frames >= sent - 2 && s.frames == (unsigned long)pcm_frames && s.lost == 3);
	/* junk does not crash the decoder */
	uint8_t junk[40] = { 0x80, 0x60, 0, 20 };
	for (int i = 12; i < 40; i++) junk[i] = (uint8_t)(i * 37);
	a2dp_packet(&s, junk, sizeof junk);
	a2dp_packet(&s, junk, 5);
	a2dp_stop(&s);
	while ((n = recv(c, buf, sizeof buf, 0)) > 0 && buf[0] == 'P') {}
	assert(n == 1 && buf[0] == 'S');
	aacEncClose(&enc);
	close(c);
	close(srv);
	unlink("sound.sock");
}

int main(void)
{
	char dir[] = "/tmp/lx06-bt-XXXXXX";
	assert(mkdtemp(dir) && !chdir(dir));
	mgmt_tests(dir);
	keys_tests();
	sdp_tests();
	avrcp_tests();
	avdtp_tests();
	media_tests();
	aac_media_tests();
	assert(!chdir("/") && !rmdir(dir));
	puts("bt: mgmt switch/pairing/keys, SDP, AVRCP, AVDTP, SBC and AAC media passed");
	return 0;
}
