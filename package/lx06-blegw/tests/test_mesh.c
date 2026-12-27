#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEQ_FILE "/tmp/lx06-blegw-tests/lx06-mesh-test.seq"
#define IV_FILE "/tmp/lx06-blegw-tests/lx06-mesh-test.iv"
#define KR_FILE "/tmp/lx06-blegw-tests/lx06-mesh-test.kr"
#include "../src/mesh.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static uint8_t air[128][31];
static size_t air_len[128];
static int air_count;
static int delivered;
static uint32_t delivered_op;
static uint8_t delivered_data[384];
static size_t delivered_len;

int hci_advertise(struct hci *h, const uint8_t *ad, size_t len, int interval_ms)
{
	(void)h; (void)interval_ms;
	if (air_count < 128) {
		memcpy(air[air_count], ad, len);
		air_len[air_count] = len;
	}
	air_count++;
	return 0;
}
int hci_advertise_kick(struct hci *h) { (void)h; return 0; }
int hci_advertise_stop(struct hci *h) { (void)h; return 0; }

static void access_cb(void *ctx, const struct mesh_rx *m)
{
	(void)ctx;
	delivered++;
	delivered_op = m->opcode;
	delivered_len = m->len;
	memcpy(delivered_data, m->params, m->len);
}

static void reset(void)
{
	unlink(SEQ_FILE);
	unlink(IV_FILE);
	unlink(KR_FILE);
	memset(&K, 0, sizeof K);
	cJSON *j = cJSON_Parse("{\"iv_index\":\"00000000\",\"primary_netkey\":{\"id\":\"00\",\"key\":\"000102030405060708090a0b0c0d0e0f\"},\"ctl_appkey\":{\"id\":\"0000000000000000\",\"key\":\"000102030405060708090a0b0c0d0e0f\",\"bind_id\":\"00\"}}");
	mesh_set_keys(j);
	cJSON_Delete(j);
	memset(&CB, 0, sizeof CB);
	CB.access = access_cb;
	memset(seen, 0, sizeof seen);
	seen_at = 0;
	memset(segs, 0, sizeof segs);
	memset(&SAR, 0, sizeof SAR);
	memset(txq, 0, sizeof txq);
	tx_head = tx_count = 0;
	tx_until = tx_kick = last_secure_beacon_ms = 0;
	seq_next = 0x200000;
	seq_limit = 0x300000;
	mesh_adv_ms = 0;
	mesh_adv_interval = 20;
	mesh_adv_kick = 0;
	air_count = delivered = 0;
	delivered_op = delivered_len = 0;
}

static void pump(int steps)
{
	for (int i = 0; i < steps; i++) mesh_tick(NULL);
}

static int decode_air(int index, struct mesh_net *n)
{
	if (index < 0 || index >= air_count || air_len[index] < 3 || air[index][1] != 0x2a) return -1;
	return mesh_net_decode(&K.nets[K.def_net_i].k, K.iv, air[index] + 2, air_len[index] - 2, n);
}

static void make_msg(uint8_t *msg, size_t len)
{
	for (size_t i = 0; i < len; i++) msg[i] = (uint8_t)(i + 1);
	msg[0] = 0x82;
	if (len > 1) msg[1] = 0x01;
}

static int check_access(const uint8_t *msg, size_t len)
{
	if (delivered != 1 || delivered_op != 0x8201 || delivered_len != len - 2) return 0;
	return !memcmp(delivered_data, msg + 2, len - 2);
}

static int test_unsegmented(void)
{
	reset();
	uint8_t msg[11];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	CHECK(!SAR.used && tx_count == 1);
	pump(2);
	CHECK(air_count == 1);
	struct mesh_net n;
	CHECK(decode_air(0, &n) == 0 && !n.ctl && n.dst == 4 && !(n.transport[0] & 0x80));
	uint8_t out[16];
	int l = mesh_app_decrypt(K.apps[K.def_app_i].key, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out);
	CHECK(l == 11 && !memcmp(out, msg, 11));
	return 0;
}

static void send_block_ack_to(uint16_t dst, uint16_t src, uint16_t seqzero, uint32_t block)
{
	struct mesh_net n = { .ctl = 1, .src = src, .dst = dst, .iv = 0 };
	n.transport[0] = 0;
	n.transport[1] = (uint8_t)((seqzero >> 6) & 0x7f);
	n.transport[2] = (uint8_t)((seqzero & 0x3f) << 2);
	n.transport[3] = (uint8_t)(block >> 24);
	n.transport[4] = (uint8_t)(block >> 16);
	n.transport[5] = (uint8_t)(block >> 8);
	n.transport[6] = (uint8_t)block;
	n.len = 7;
	lower(&n, 0, K.def_net_i);
}

static void send_block_ack(uint16_t src, uint16_t seqzero, uint32_t block)
{
	send_block_ack_to(MESH_OWN_ADDR, src, seqzero, block);
}

static int test_two_segments_and_ack(void)
{
	reset();
	uint8_t msg[12], joined[16], out[16];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	CHECK(SAR.used && SAR.segn == 1 && SAR.initial == 2);
	pump(4);
	CHECK(air_count == 2 && SAR.used && !SAR.initial);
	for (int i = 0; i < 2; i++) {
		struct mesh_net n;
		CHECK(decode_air(i, &n) == 0 && n.seq == SAR.seq0 + (uint32_t)i);
		const uint8_t *t = n.transport;
		CHECK((t[0] & 0xc0) == 0xc0 && (t[3] & 0x1f) == 1);
		CHECK(((t[2] & 3) << 3 | t[3] >> 5) == i);
		size_t chunk = n.len - 4;
		CHECK(chunk == (i == 0 ? 12u : 4u));
		memcpy(joined + 12 * i, t + 4, chunk);
	}
	CHECK(mesh_app_decrypt(K.apps[K.def_app_i].key, 0, SAR.seq0, MESH_OWN_ADDR, 4, 0, joined, 16, out) == 12);
	CHECK(!memcmp(out, msg, 12));
	send_block_ack(4, SAR.seqzero, 1);
	SAR.next_retry = 0;
	pump(4);
	CHECK(air_count == 3); /* only missing segment 1 was retransmitted */
	struct mesh_net n;
	CHECK(decode_air(2, &n) == 0);
	CHECK(((n.transport[2] & 3) << 3 | n.transport[3] >> 5) == 1);
	send_block_ack(4, SAR.seqzero, 2);
	pump(2);
	CHECK(!SAR.used && SAR.ack == 3);
	return 0;
}

static int test_max_segments_and_group(void)
{
	reset();
	uint8_t msg[380], joined[384], out[384];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send(MESH_GROUP, msg, sizeof msg) == 0);
	CHECK(SAR.used && SAR.segn == 31);
	pump(70);
	CHECK(air_count == 32 && !SAR.used); /* group messages complete without an ACK */
	for (int i = 0; i < 32; i++) {
		struct mesh_net n;
		CHECK(decode_air(i, &n) == 0 && (n.transport[3] & 0x1f) == 31);
		memcpy(joined + 12 * i, n.transport + 4, n.len - 4);
	}
	CHECK(mesh_app_decrypt(K.apps[K.def_app_i].key, 0, SAR.seq0, MESH_OWN_ADDR, MESH_GROUP, 0, joined, sizeof joined, out) == 380);
	CHECK(!memcmp(out, msg, 380));
	uint8_t too_long[381];
	CHECK(mesh_send(MESH_GROUP, too_long, sizeof too_long) == -1);
	return 0;
}

static void feed_segment(uint32_t seq0, uint16_t src, uint16_t dst, int sego, int segn,
			 const uint8_t *up, size_t ulen)
{
	struct mesh_net n = { .ctl = 0, .ttl = 7, .seq = seq0 + (uint32_t)sego, .src = src, .dst = dst, .iv = 0 };
	size_t off = 12 * (size_t)sego, chunk = ulen - off;
	if (chunk > 12) chunk = 12;
	n.transport[0] = (uint8_t)(0xc0 | K.apps[K.def_app_i].aid);
	n.transport[1] = (uint8_t)((seq0 >> 6) & 0x7f);
	n.transport[2] = (uint8_t)((seq0 & 0x3f) << 2 | sego >> 3);
	n.transport[3] = (uint8_t)((sego & 7) << 5 | segn);
	memcpy(n.transport + 4, up + off, chunk);
	n.len = 4 + chunk;
	lower(&n, -40, K.def_net_i);
}

static int test_address_change(void)
{
	reset();
	uint8_t msg[12], up[16];
	make_msg(msg, sizeof msg);
	CHECK(mesh_own_addr() == 3 && !mesh_send(4, msg, sizeof msg));
	pump(1);
	CHECK(air_count == 1 && SAR.used);
	uint32_t next = seq_next;
	cJSON *doc = cJSON_Parse("{\"result\":{\"uni_address\":8,"
		"\"primary_netkey\":{\"key\":\"000102030405060708090a0b0c0d0e0f\"},"
		"\"ctl_appkey\":{\"key\":\"000102030405060708090a0b0c0d0e0f\"}}}");
	CHECK(!mesh_set_keys(doc) && mesh_own_addr() == 8 && !SAR.used);
	cJSON *addr = cJSON_GetObjectItem(cJSON_GetObjectItem(doc, "result"), "uni_address");
	cJSON_SetNumberValue(addr, 0x8000);
	CHECK(mesh_set_keys(doc) < 0 && mesh_own_addr() == 8);
	cJSON_Delete(doc);
	CHECK(!mesh_send(4, msg, sizeof msg));
	pump(1);
	CHECK(SAR.initial == 2);
	pump(3);
	struct mesh_net n;
	CHECK(air_count == 3 && !decode_air(1, &n) && n.src == 8 && n.seq == next);
	send_block_ack_to(3, 4, SAR.seqzero, 3);
	CHECK(!SAR.ack);
	send_block_ack_to(8, 4, SAR.seqzero, 3);
	CHECK(SAR.ack == 3);
	for (int dst = 3; dst <= 8; dst += 5) {
		uint32_t seq = 0x200100 + dst;
		CHECK(mesh_app_encrypt(K.apps[0].key, 0, seq, 4, dst, 0, msg, sizeof msg, up) == 16);
		feed_segment(seq, 4, dst, 0, 1, up, sizeof up);
		feed_segment(seq, 4, dst, 1, 1, up, sizeof up);
		pump(2);
		CHECK(air_count == (dst == 3 ? 3 : 4));
	}
	CHECK(!decode_air(3, &n) && n.ctl && n.src == 8 && n.dst == 4);
	return 0;
}

static int test_receive_reassembly_and_ack(void)
{
	reset();
	uint8_t msg[12], up[16];
	make_msg(msg, sizeof msg);
	uint32_t seq0 = 0x201fc0;
	uint16_t src = 0x1234;
	CHECK(mesh_app_encrypt(K.apps[K.def_app_i].key, 0, seq0, src, MESH_OWN_ADDR, 0, msg, sizeof msg, up) == 16);
	feed_segment(seq0, src, MESH_OWN_ADDR, 1, 1, up, sizeof up);
	CHECK(delivered == 0 && tx_count == 0);
	feed_segment(seq0, src, MESH_OWN_ADDR, 0, 1, up, sizeof up);
	CHECK(delivered == 1 && check_access(msg, sizeof msg));
	CHECK(tx_count == 1); /* completed unicast is acknowledged */
	pump(2);
	CHECK(air_count == 1);
	struct mesh_net n;
	CHECK(decode_air(0, &n) == 0 && n.ctl && n.src == MESH_OWN_ADDR && n.dst == src && n.len == 7);
	CHECK(n.transport[0] == 0 && n.transport[1] == 0x7f); /* SeqZero 0x1fc0, not OBO */
	CHECK(n.transport[6] == 3);
	feed_segment(seq0, src, MESH_OWN_ADDR, 0, 1, up, sizeof up);
	CHECK(delivered == 1 && tx_count == 1); /* duplicate segment: another ACK, no duplicate access */
	duplicate_lower(&n, K.def_net_i, 0);
	CHECK(delivered == 1);
	return 0;
}

static int test_group_receive_has_no_ack(void)
{
	reset();
	uint8_t msg[12], up[16];
	make_msg(msg, sizeof msg);
	uint32_t seq0 = 0x1fff; /* last segment crosses the SeqZero boundary when sent out of order */
	uint16_t src = 0x1234;
	CHECK(mesh_app_encrypt(K.apps[K.def_app_i].key, 0, seq0, src, MESH_GROUP, 0, msg, sizeof msg, up) == 16);
	feed_segment(seq0, src, MESH_GROUP, 0, 1, up, sizeof up);
	feed_segment(seq0, src, MESH_GROUP, 1, 1, up, sizeof up);
	CHECK(delivered == 1 && check_access(msg, sizeof msg) && tx_count == 0);
	return 0;
}

static int test_invalid_and_incomplete(void)
{
	reset();
	uint8_t msg[12], up[16];
	make_msg(msg, sizeof msg);
	uint32_t seq0 = 0x3000;
	uint16_t src = 0x1234;
	CHECK(mesh_app_encrypt(K.apps[K.def_app_i].key, 0, seq0, src, MESH_OWN_ADDR, 0, msg, sizeof msg, up) == 16);
	struct mesh_net n = { .ctl = 0, .ttl = 7, .seq = seq0, .src = src, .dst = MESH_OWN_ADDR, .iv = 0 };
	n.transport[0] = (uint8_t)(0xc0 | K.apps[K.def_app_i].aid);
	n.transport[1] = 0;
	n.transport[2] = 0;
	n.transport[3] = 1;
	n.transport[4] = 0;
	n.len = 5; /* non-final segment with fewer than 12 bytes */
	lower(&n, 0, K.def_net_i);
	CHECK(delivered == 0 && !segs[0].used);

	feed_segment(seq0, src, MESH_OWN_ADDR, 1, 1, up, sizeof up);
	CHECK(segs[0].used && segs[0].got == 2);
	feed_segment(seq0, src, MESH_OWN_ADDR, 0, 2, up, sizeof up); /* SegN changed */
	CHECK(delivered == 0 && segs[0].got == 2);
	segs[0].ack_next = 0;
	sar_maintenance(now_ms());
	CHECK(tx_count == 1); /* incomplete block ACK contains only segment 1 */
	pump(2);
	CHECK(decode_air(0, &n) == 0 && n.ctl && n.transport[6] == 2);
	segs[0].t = now_ms() - 10001;
	sar_maintenance(now_ms());
	CHECK(!segs[0].used && delivered == 0);

	memset(segs, 0, sizeof segs);
	feed_segment(seq0, src, MESH_OWN_ADDR, 1, 1, up, sizeof up);
	n.seq = seq0 + 2; /* first segment has a sequence not belonging to this SAR */
	n.transport[0] = (uint8_t)(0xc0 | K.apps[K.def_app_i].aid);
	n.transport[1] = (uint8_t)((seq0 >> 6) & 0x7f);
	n.transport[2] = (uint8_t)((seq0 & 0x3f) << 2);
	n.transport[3] = 1;
	memcpy(n.transport + 4, up, 12);
	n.len = 16;
	lower(&n, 0, K.def_net_i);
	CHECK(delivered == 0 && segs[0].got == 2);
	return 0;
}

static int test_multiple_keys(void)
{
	unlink(KR_FILE);
	unlink(IV_FILE);
	memset(&K, 0, sizeof K);
	memset(&CB, 0, sizeof CB);
	CB.access = access_cb;
	mesh_adv_ms = 0;
	mesh_adv_interval = 20;
	mesh_adv_kick = 0;
	delivered = delivered_op = delivered_len = 0;
	const char *doc =
		"{\"result\":{\"iv_index\":\"00000002\","
		"\"primary_netkey\":{\"id\":\"00\",\"key\":\"000102030405060708090a0b0c0d0e0f\"},"
		"\"ctl_appkey\":{\"id\":\"0000000000000001\",\"key\":\"101112131415161718191a1b1c1d1e1f\",\"bind_id\":\"00\"},"
		"\"netkey_list\":[{\"id\":\"00\",\"key\":\"000102030405060708090a0b0c0d0e0f\"},"
		"{\"id\":\"01\",\"key\":\"202122232425262728292a2b2c2d2e2f\"}],"
		"\"appkey_list\":[{\"id\":\"0000000000000001\",\"key\":\"101112131415161718191a1b1c1d1e1f\",\"bind_id\":\"00\"},"
		"{\"id\":\"0000000000000002\",\"key\":\"303132333435363738393a3b3c3d3e3f\",\"bind_id\":\"01\"}]}}";
	cJSON *j = cJSON_Parse(doc);
	CHECK(j && mesh_set_keys(j) == 0);
	cJSON_Delete(j);
	int nn = 0, na = 0;
	mesh_key_counts(&nn, &na);
	CHECK(nn == 2 && na == 2);
	CHECK(K.def_net_i == net_find(0) && K.def_app_i == app_find(1, 0));
	CHECK(mesh_iv() == 2);

	memset(seen, 0, sizeof seen);
	memset(segs, 0, sizeof segs);
	memset(&SAR, 0, sizeof SAR);
	memset(txq, 0, sizeof txq);
	tx_head = tx_count = 0;
	tx_until = 0;
	seq_next = 0x200000;
	seq_limit = 0x300000;
	air_count = 0;
	uint8_t msg[11];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send_keys(4, msg, sizeof msg, MESH_KEY_DEFAULT, MESH_KEY_DEFAULT) == 0);
	pump(2);
	CHECK(air_count == 1);
	struct mesh_net n;
	CHECK(mesh_net_decode(&K.nets[net_find(0)].k, mesh_iv(), air[0] + 2, air_len[0] - 2, &n) == 0);
	uint8_t out[16];
	CHECK(mesh_app_decrypt(K.apps[app_find(1, 0)].key, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1,
			       n.len - 1, out) == 11 && !memcmp(out, msg, 11));
	CHECK(mesh_send_keys(4, msg, sizeof msg, 1, 2) == 0);
	pump(2);
	CHECK(air_count == 2);
	CHECK(mesh_net_decode(&K.nets[net_find(0)].k, mesh_iv(), air[1] + 2, air_len[1] - 2, &n) != 0);
	CHECK(mesh_net_decode(&K.nets[net_find(1)].k, mesh_iv(), air[1] + 2, air_len[1] - 2, &n) == 0);
	CHECK(mesh_app_decrypt(K.apps[app_find(2, 1)].key, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1,
			       n.len - 1, out) == 11 && !memcmp(out, msg, 11));
	CHECK(mesh_send_keys(4, msg, sizeof msg, 1, 1) == -1); /* app 1 is not bound to net 1 */

	/* Force an AID collision: authenticated MIC must still pick app 2 without uploading garbage. */
	K.apps[app_find(2, 1)].aid = K.apps[app_find(1, 0)].aid;
	memset(seen, 0, sizeof seen);
	memset(segs, 0, sizeof segs);
	delivered = 0;
	uint8_t up[16], pdu[32];
	uint16_t src = 0x1234;
	CHECK(mesh_app_encrypt(K.apps[app_find(2, 1)].key, 0, 0x55, src, MESH_OWN_ADDR, mesh_iv(), msg, 2 + 2, up) == 2 + 2 + 4);
	struct mesh_net nn2 = { .ctl = 0, .ttl = 7, .seq = 0x55, .src = src, .dst = MESH_OWN_ADDR, .iv = mesh_iv() };
	nn2.transport[0] = (uint8_t)(0x40 | K.apps[app_find(2, 1)].aid);
	memcpy(nn2.transport + 1, up, 8);
	nn2.len = 9;
	int pl = mesh_net_encode(&K.nets[net_find(1)].k, &nn2, pdu + 2, 30);
	CHECK(pl > 0);
	uint8_t ad[31];
	ad[0] = (uint8_t)(pl + 1);
	ad[1] = 0x2a;
	memcpy(ad + 2, pdu + 2, (size_t)pl);
	struct hci_adv adv = { .addr = { 0xaa }, .data = ad, .len = (size_t)pl + 2, .rssi = -30 };
	mesh_on_adv(NULL, &adv);
	CHECK(delivered == 1 && delivered_op == 0x8201 && delivered_len == 2);
	return 0;
}

static int test_beacon_and_iv(void)
{
	reset();
	uint8_t nk[16];
	for (int i = 0; i < 16; i++) nk[i] = (uint8_t)i;
	uint8_t nid[8], bk[16];
	CHECK(mesh_k3(nk, nid) == 0 && mesh_beacon_key(nk, bk) == 0);
	uint8_t want_nid[8] = { 0xa6, 0xd6, 0x45, 0x33, 0x42, 0x71, 0x1b, 0x5c };
	uint8_t want_bk[16] = { 0xab, 0xdc, 0x89, 0x01, 0x9c, 0xd6, 0x51, 0x77,
				0xf6, 0xc8, 0xfd, 0x6b, 0x41, 0x8b, 0xb5, 0x7a };
	CHECK(!memcmp(nid, want_nid, 8) && !memcmp(bk, want_bk, 16));

	uint8_t bcn[22] = { 0x01, 0x02, 0xa6, 0xd6, 0x45, 0x33, 0x42, 0x71, 0x1b, 0x5c,
			    0, 0, 0, 3, 0x1a, 0x8c, 0x95, 0xd0, 0xe1, 0xd3, 0x93, 0xc8 };
	int flags = 0;
	uint32_t iv = 0;
	CHECK(mesh_beacon_verify(nk, bcn, sizeof bcn, &flags, &iv) == 0 && flags == 2 && iv == 3);
	bcn[21] ^= 1;
	CHECK(mesh_beacon_verify(nk, bcn, sizeof bcn, &flags, &iv) != 0);
	bcn[21] ^= 1;

	K.iv = 2;
	K.iv_update = 0;
	uint8_t ad[31];
	ad[0] = 23; /* 1 type + 22 beacon */
	ad[1] = 0x2b;
	memcpy(ad + 2, bcn, 22);
	struct hci_adv adv = { .data = ad, .len = 24, .rssi = -40 };
	mesh_on_adv(NULL, &adv);
	CHECK(K.iv == 3 && K.iv_update == 1 && tx_iv() == 2);
	CHECK(mesh_iv() == 3 && mesh_iv_update() == 1 && mesh_key_refresh() == 0);

	/* TX in update state uses the previous IV, which RX accepts alongside the current IV. */
	reset();
	K.iv = 3;
	K.iv_update = 1;
	uint8_t msg[11];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	pump(2);
	struct mesh_net n;
	int msg_at = -1;
	for (int i = 0; i < air_count && i < 8; i++)
		if (air[i][1] == 0x2a) { msg_at = i; break; }
	CHECK(msg_at >= 0 && mesh_net_decode(&K.nets[K.def_net_i].k, 3, air[msg_at] + 2, air_len[msg_at] - 2, &n) == 0);
	CHECK(n.iv == 2);

	/* Flag clear at the same authenticated IV ends update; no key refresh is active. */
	uint8_t bcn0[22];
	CHECK(mesh_beacon_build(nk, 0, 3, bcn0) == 0);
	memcpy(ad + 2, bcn0, 22);
	mesh_on_adv(NULL, &adv);
	CHECK(K.iv == 3 && K.iv_update == 0 && mesh_key_refresh() == 0 && tx_iv() == 3);
	FILE *f = fopen(IV_FILE, "r");
	CHECK(f != NULL);
	unsigned piv = 0, pk = 0, pu = 0;
	unsigned since = 0;
	int nf = fscanf(f, "%u %u %u %u", &piv, &pu, &pk, &since);
	fclose(f);
	CHECK(nf == 4 && piv == 3 && pu == 0 && pk == 0);

	/* A stale lower authenticated IV must never make the gateway regress. */
	mesh_on_adv(NULL, &adv); /* same */
	K.iv = 9;
	K.iv_update = 0;
	mesh_on_adv(NULL, &adv);
	CHECK(K.iv == 9);
	return 0;
}

static int test_iv_trigger(void)
{
	reset();
	K.iv = 10;
	K.iv_update = 0;
	seq_next = 0xfff000;
	seq_limit = 0x1000000;
	uint32_t seq = 0;
	CHECK(seq_take(&seq) == 0 && seq == 0xfff000);
	CHECK(K.iv == 11 && K.iv_update == 1 && tx_iv() == 10);
	air_count = 0;
	mesh_tick(NULL);
	pump(2);
	CHECK(air_count == 1 && air_len[0] == 24 && air[0][1] == 0x2b);
	int flags = 0;
	uint32_t biv = 0;
	CHECK(mesh_beacon_verify(K.nets[K.def_net_i].k.net, air[0] + 2, 22, &flags, &biv) == 0);
	CHECK(flags == 2 && biv == 11);
	return 0;
}

static const char *const OLD_NET = "000102030405060708090a0b0c0d0e0f";
static const char *const OLD_APP = "000102030405060708090a0b0c0d0e0f";
static const char *const NEW_NET = "404142434445464748494a4b4c4d4e4f";
static const char *const NEW_APP = "505152535455565758595a5b5c5d5e5f";

static int key_is(const uint8_t k[16], const char *hex)
{
	uint8_t want[16];
	return !hex16(hex, want) && !memcmp(k, want, 16);
}

static int update_doc(const char *nethex, const char *apphex)
{
	char doc[700];
	snprintf(doc, sizeof doc,
		 "{\"result\":{\"iv_index\":\"00000000\","
		 "\"primary_netkey\":{\"id\":\"00\",\"key\":\"%s\"},"
		 "\"ctl_appkey\":{\"id\":\"0000000000000000\",\"key\":\"%s\",\"bind_id\":\"00\"},"
		 "\"netkey_list\":[{\"id\":\"00\",\"key\":\"%s\"}],"
		 "\"appkey_list\":[{\"id\":\"0000000000000000\",\"key\":\"%s\",\"bind_id\":\"00\"}]}}",
		 nethex, apphex, nethex, apphex);
	cJSON *j = cJSON_Parse(doc);
	int rc = j ? mesh_set_keys(j) : -1;
	cJSON_Delete(j);
	return rc;
}

static int find_air(int type, int start)
{
	for (int i = start; i < air_count && i < 128; i++)
		if (air_len[i] >= 3 && air[i][1] == type) return i;
	return -1;
}

static int decode_air_key(int index, const struct mesh_netkeys *nk, struct mesh_net *n)
{
	if (index < 0 || index >= air_count || air_len[index] < 3 || air[index][1] != 0x2a) return -1;
	return mesh_net_decode(nk, K.iv, air[index] + 2, air_len[index] - 2, n);
}

static void feed_beacon(const char *nethex, int flags, uint32_t iv)
{
	uint8_t raw[16], bcn[22], ad[31];
	if (hex16(nethex, raw) || mesh_beacon_build(raw, flags, iv, bcn)) return;
	ad[0] = 23;
	ad[1] = 0x2b;
	memcpy(ad + 2, bcn, 22);
	struct hci_adv adv = { .data = ad, .len = 24, .rssi = -40 };
	mesh_on_adv(NULL, &adv);
}

static int feed_packet(const char *nethex, const char *apphex, uint32_t seq, const uint8_t *msg, size_t len)
{
	uint8_t raw[16], appraw[16], up[64], pdu[32], ad[31], aid;
	if (hex16(nethex, raw) || hex16(apphex, appraw)) return -1;
	struct mesh_netkeys nk;
	if (mesh_k2(raw, &nk) || mesh_k4(appraw, &aid)) return -1;
	int ul = mesh_app_encrypt(appraw, 0, seq, 0x1234, MESH_OWN_ADDR, mesh_iv(), msg, len, up);
	if (ul < 0) return -1;
	struct mesh_net n = { .ctl = 0, .ttl = 7, .seq = seq, .src = 0x1234, .dst = MESH_OWN_ADDR, .iv = mesh_iv() };
	n.transport[0] = (uint8_t)(0x40 | aid);
	memcpy(n.transport + 1, up, (size_t)ul);
	n.len = 1 + (size_t)ul;
	int pl = mesh_net_encode(&nk, &n, pdu + 2, sizeof pdu - 2);
	if (pl < 0 || pl + 2 > (int)sizeof ad) return -1;
	ad[0] = (uint8_t)(pl + 1);
	ad[1] = 0x2a;
	memcpy(ad + 2, pdu + 2, (size_t)pl);
	memset(seen, 0, sizeof seen);
	seen_at = 0;
	memset(segs, 0, sizeof segs);
	delivered = delivered_op = delivered_len = 0;
	struct hci_adv adv = { .addr = { 0xaa }, .data = ad, .len = (size_t)pl + 2, .rssi = -30 };
	mesh_on_adv(NULL, &adv);
	return delivered;
}

static int test_key_refresh_phases(void)
{
	reset();
	uint8_t oldraw[16], newraw[16], oldapp[16], newapp[16];
	CHECK(!hex16(OLD_NET, oldraw) && !hex16(NEW_NET, newraw));
	CHECK(!hex16(OLD_APP, oldapp) && !hex16(NEW_APP, newapp));
	struct mesh_netkeys oldnk, newnk;
	CHECK(mesh_k2(oldraw, &oldnk) == 0 && mesh_k2(newraw, &newnk) == 0);
	CHECK(mesh_key_refresh_phase() == 0 && mesh_key_refresh() == 0);
	CHECK(mesh_key_refresh_phase_get(0) == 0 && mesh_key_refresh_phase_get(7) == -1);
	CHECK(mesh_key_refresh_phase_set(0, 2) == -1);
	CHECK(mesh_key_refresh_phase_set(0, 3) == 0);
	/* AppKey-only change is not accepted in Phase 0 */
	CHECK(update_doc(OLD_NET, NEW_APP) == -1);
	CHECK(mesh_key_refresh_phase() == 0);
	int ai = app_find(0, 0);
	CHECK(ai >= 0 && !K.apps[ai].has_new && key_is(K.apps[ai].key, OLD_APP));
	/* a different NetKey starts Phase 1 and stages the new NetKey and AppKey */
	CHECK(update_doc(NEW_NET, NEW_APP) == 0);
	CHECK(mesh_key_refresh_phase() == 1 && mesh_key_refresh() == 0);
	int ni = net_find(0);
	ai = app_find(0, 0);
	CHECK(ni >= 0 && ai >= 0);
	struct net_ent *ne = &K.nets[ni];
	struct app_ent *ae = &K.apps[ai];
	CHECK(ne->kr_phase == KR_PHASE_1 && ne->has_new);
	CHECK(key_is(ne->k.net, OLD_NET) && key_is(ne->new_k.net, NEW_NET));
	CHECK(ae->has_new && key_is(ae->key, OLD_APP) && key_is(ae->new_key, NEW_APP));
	/* same cloud document is idempotent; in Phase 1 an AppKey update may replace the staged key */
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 1);
	const char *alt_app = "606162636465666768696a6b6c6d6e6f";
	CHECK(update_doc(NEW_NET, alt_app) == 0 && mesh_key_refresh_phase() == 1);
	CHECK(key_is(K.apps[app_find(0, 0)].new_key, alt_app));
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && key_is(K.apps[app_find(0, 0)].new_key, NEW_APP));

	/* Phase 1 transmits with old keys */
	air_count = 0;
	uint8_t msg[11];
	make_msg(msg, sizeof msg);
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	pump(2);
	int midx = find_air(0x2a, 0);
	CHECK(midx >= 0);
	struct mesh_net n;
	uint8_t out[16];
	CHECK(decode_air_key(midx, &oldnk, &n) == 0);
	CHECK(decode_air_key(midx, &newnk, &(struct mesh_net){ 0 }) != 0);
	CHECK(mesh_app_decrypt(oldapp, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) == 11);
	CHECK(!memcmp(out, msg, 11));
	CHECK(mesh_app_decrypt(newapp, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) < 0);

	/* Phase 1 receives with old and new NetKey/AppKey pairs */
	uint32_t seq = 0x101;
	CHECK(feed_packet(OLD_NET, OLD_APP, seq++, msg, sizeof msg) == 1 && check_access(msg, sizeof msg));
	CHECK(feed_packet(NEW_NET, NEW_APP, seq++, msg, sizeof msg) == 1 && check_access(msg, sizeof msg));
	/* an old-key normal beacon does not advance the phase */
	feed_beacon(OLD_NET, 0, 0);
	CHECK(mesh_key_refresh_phase() == 1 && mesh_key_refresh() == 0);
	/* a new-key beacon with KR=1 enters Phase 2 */
	feed_beacon(NEW_NET, 1, 0);
	CHECK(mesh_key_refresh_phase() == 2 && mesh_key_refresh() == 1);
	CHECK(ne->kr_phase == KR_PHASE_2 && ne->beacon_pending == 1);

	/* Phase 2 transmits with new keys and advertises a KR=1 beacon under the new NetKey */
	air_count = 0;
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	pump(6);
	midx = find_air(0x2a, 0);
	CHECK(midx >= 0);
	CHECK(decode_air_key(midx, &newnk, &n) == 0);
	CHECK(decode_air_key(midx, &oldnk, &(struct mesh_net){ 0 }) != 0);
	CHECK(mesh_app_decrypt(newapp, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) == 11);
	CHECK(!memcmp(out, msg, 11));
	CHECK(mesh_app_decrypt(oldapp, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) < 0);
	int bidx = find_air(0x2b, 0);
	CHECK(bidx >= 0);
	int bflags = 0;
	uint32_t biv = 0;
	CHECK(mesh_beacon_verify(newraw, air[bidx] + 2, 22, &bflags, &biv) == 0 && (bflags & 1) && biv == mesh_iv());
	/* Phase 2 still receives both old and new packets */
	CHECK(feed_packet(OLD_NET, OLD_APP, seq++, msg, sizeof msg) == 1 && check_access(msg, sizeof msg));
	CHECK(feed_packet(NEW_NET, NEW_APP, seq++, msg, sizeof msg) == 1 && check_access(msg, sizeof msg));
	/* but ignores old-key beacons */
	K.iv = 0;
	K.iv_update = 0;
	feed_beacon(OLD_NET, 0, 5);
	CHECK(K.iv == 0 && mesh_key_refresh_phase() == 2);

	/* a new-key beacon with KR=0 revokes the old keys */
	feed_beacon(NEW_NET, 0, 0);
	CHECK(mesh_key_refresh_phase() == 0 && mesh_key_refresh() == 0);
	CHECK(!ne->has_new && key_is(ne->k.net, NEW_NET));
	CHECK(!ae->has_new && key_is(ae->key, NEW_APP));
	CHECK(ne->beacon_pending == 1);
	CHECK(feed_packet(OLD_NET, OLD_APP, seq++, msg, sizeof msg) == 0);
	CHECK(feed_packet(NEW_NET, NEW_APP, seq++, msg, sizeof msg) == 1 && check_access(msg, sizeof msg));
	return 0;
}

static int test_key_refresh_skip_and_persist(void)
{
	/* Phase 1 can skip Phase 2 on a new-key beacon with KR=0 */
	reset();
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 1);
	feed_beacon(NEW_NET, 0, 0);
	CHECK(mesh_key_refresh_phase() == 0 && mesh_key_refresh() == 0);
	int ni = net_find(0), ai = app_find(0, 0);
	CHECK(ni >= 0 && ai >= 0);
	CHECK(!K.nets[ni].has_new && key_is(K.nets[ni].k.net, NEW_NET));
	CHECK(!K.apps[ai].has_new && key_is(K.apps[ai].key, NEW_APP));

	/* Phase 1 survives a restart with either the old or the new cloud document cached */
	reset();
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 1);
	FILE *f = fopen(KR_FILE, "r");
	CHECK(f != NULL);
	fclose(f);
	memset(&K, 0, sizeof K);
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 1);
	ni = net_find(0);
	ai = app_find(0, 0);
	CHECK(ni >= 0 && ai >= 0 && K.nets[ni].has_new && K.apps[ai].has_new);
	CHECK(key_is(K.nets[ni].k.net, OLD_NET) && key_is(K.nets[ni].new_k.net, NEW_NET));
	CHECK(key_is(K.apps[ai].key, OLD_APP) && key_is(K.apps[ai].new_key, NEW_APP));
	memset(&K, 0, sizeof K);
	CHECK(update_doc(OLD_NET, OLD_APP) == 0 && mesh_key_refresh_phase() == 1);
	ni = net_find(0);
	ai = app_find(0, 0);
	CHECK(ni >= 0 && ai >= 0 && K.nets[ni].has_new && K.apps[ai].has_new);
	CHECK(key_is(K.nets[ni].k.net, OLD_NET) && key_is(K.nets[ni].new_k.net, NEW_NET));

	/* Phase 2 persists, Phase 3 via the explicit transition persists the new keys */
	memset(&K, 0, sizeof K);
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase_set(0, 2) == 0);
	CHECK(mesh_key_refresh_phase() == 2 && mesh_key_refresh() == 1);
	memset(&K, 0, sizeof K);
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 2 && mesh_key_refresh() == 1);
	CHECK(mesh_key_refresh_phase_set(0, 2) == 0);
	CHECK(mesh_key_refresh_phase_set(0, 3) == 0 && mesh_key_refresh_phase() == 0);
	memset(&K, 0, sizeof K);
	CHECK(update_doc(NEW_NET, NEW_APP) == 0 && mesh_key_refresh_phase() == 0);
	ni = net_find(0);
	ai = app_find(0, 0);
	CHECK(ni >= 0 && ai >= 0 && !K.nets[ni].has_new && !K.apps[ai].has_new);
	CHECK(key_is(K.nets[ni].k.net, NEW_NET) && key_is(K.apps[ai].key, NEW_APP));
	return 0;
}

static int multi_doc(const char *net0, const char *app0, const char *net1, const char *app2)
{
	char doc[900];
	snprintf(doc, sizeof doc,
		 "{\"result\":{\"iv_index\":\"00000000\","
		 "\"primary_netkey\":{\"id\":\"00\",\"key\":\"%s\"},"
		 "\"ctl_appkey\":{\"id\":\"00\",\"key\":\"%s\",\"bind_id\":\"00\"},"
		 "\"netkey_list\":[{\"id\":\"00\",\"key\":\"%s\"},{\"id\":\"01\",\"key\":\"%s\"}],"
		 "\"appkey_list\":[{\"id\":\"00\",\"key\":\"%s\",\"bind_id\":\"00\"},"
		 "{\"id\":\"02\",\"key\":\"%s\",\"bind_id\":\"01\"}]}}",
		 net0, app0, net0, net1, app0, app2);
	cJSON *j = cJSON_Parse(doc);
	int rc = j ? mesh_set_keys(j) : -1;
	cJSON_Delete(j);
	return rc;
}

static int test_key_refresh_multi_net(void)
{
	reset();
	const char *net1_old = "202122232425262728292a2b2c2d2e2f";
	const char *net1_new = "707172737475767778797a7b7c7d7e7f";
	const char *app2_old = "303132333435363738393a3b3c3d3e3f";
	const char *app2_new = "808182838485868788898a8b8c8d8e8f";
	CHECK(multi_doc(OLD_NET, OLD_APP, net1_old, app2_old) == 0);
	CHECK(mesh_key_refresh_phase_get(0) == 0 && mesh_key_refresh_phase_get(1) == 0);
	CHECK(multi_doc(NEW_NET, NEW_APP, net1_new, app2_new) == 0);
	CHECK(mesh_key_refresh_phase_get(0) == KR_PHASE_1 && mesh_key_refresh_phase_get(1) == KR_PHASE_1);
	/* only NetKey 1 moves to Phase 2; NetKey 0 stays in Phase 1 */
	CHECK(mesh_key_refresh_phase_set(1, 2) == 0);
	CHECK(mesh_key_refresh_phase_get(0) == KR_PHASE_1 && mesh_key_refresh_phase_get(1) == KR_PHASE_2);
	CHECK(mesh_key_refresh_phase_set(2, 2) == -1);
	uint8_t msg[11], oldraw[16], newraw[16], oldapp[16], newapp[16];
	uint8_t raw1[16], raw2[16], app2oldraw[16], app2newraw[16], out[16];
	make_msg(msg, sizeof msg);
	CHECK(!hex16(OLD_NET, oldraw) && !hex16(NEW_NET, newraw));
	CHECK(!hex16(OLD_APP, oldapp) && !hex16(NEW_APP, newapp));
	CHECK(!hex16(net1_old, raw1) && !hex16(net1_new, raw2));
	CHECK(!hex16(app2_old, app2oldraw) && !hex16(app2_new, app2newraw));
	struct mesh_netkeys oldnk, newnk, old1, new1;
	CHECK(mesh_k2(oldraw, &oldnk) == 0 && mesh_k2(newraw, &newnk) == 0);
	CHECK(mesh_k2(raw1, &old1) == 0 && mesh_k2(raw2, &new1) == 0);
	(void)newnk;

	/* default NetKey (phase 1) still transmits old; NetKey 1 (phase 2) transmits new */
	air_count = 0;
	CHECK(mesh_send(4, msg, sizeof msg) == 0);
	pump(2);
	int i0 = find_air(0x2a, 0);
	CHECK(i0 >= 0);
	struct mesh_net n;
	CHECK(decode_air_key(i0, &oldnk, &n) == 0);
	CHECK(mesh_app_decrypt(oldapp, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) == 11);
	CHECK(mesh_send_keys(4, msg, sizeof msg, 1, 2) == 0);
	pump(2);
	int i1 = find_air(0x2a, i0 + 1);
	CHECK(i1 >= 0);
	CHECK(decode_air_key(i1, &new1, &n) == 0);
	CHECK(decode_air_key(i1, &old1, &(struct mesh_net){ 0 }) != 0);
	CHECK(mesh_app_decrypt(app2newraw, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) == 11);
	CHECK(mesh_app_decrypt(app2oldraw, 0, n.seq, n.src, n.dst, n.iv, n.transport + 1, n.len - 1, out) < 0);

	/* revoking only NetKey 0 leaves NetKey 1 in Phase 2 */
	CHECK(mesh_key_refresh_phase_set(0, 3) == 0);
	CHECK(mesh_key_refresh_phase_get(0) == KR_PHASE_0 && mesh_key_refresh_phase_get(1) == KR_PHASE_2);
	CHECK(K.nets[net_find(1)].has_new && K.apps[app_find(2, 1)].has_new);
	CHECK(K.nets[net_find(0)].kr_phase == KR_PHASE_0 && !K.nets[net_find(0)].has_new);
	CHECK(key_is(K.nets[net_find(0)].k.net, NEW_NET) && key_is(K.apps[app_find(0, 0)].key, NEW_APP));
	return 0;
}

static int test_bearer(void)
{
	reset();
	struct pb_link l = {0};
	uint8_t uuid[16] = { 3, 0x8f, 1, 2 };
	CHECK(!pb_open(&l, uuid, 0));
	CHECK(!mesh_send(4, (uint8_t[]){0x82,1}, 2));
	CHECK(mesh_pb_tick(&l, 1) < 0 && tx_count == 1);
	mesh_tick(NULL);
	mesh_tick(NULL);
	CHECK(!mesh_pb_tick(&l, 2));
	mesh_tick(NULL);
	CHECK(air_count == 2 && air[0][1] == 0x2a && air[1][1] == 0x29);
	CHECK(air_len[1] == 24 && air[1][7] == 3 && !memcmp(air[1] + 8, uuid, 16));
	uint8_t ad[31];
	CHECK(!pb_next(&l, 501, ad) && pb_next(&l, 502, ad) == 24 && !memcmp(ad, air[1], 24));
	ad[0] = 7; ad[7] = 7; ad[2] ^= 1;
	CHECK(!pb_receive(&l, ad, 8, 503) && l.state == PB_OPENING);
	ad[2] ^= 1;
	CHECK(!pb_receive(&l, ad, 8, 503) && l.state == PB_OPEN);
	uint8_t pdu[65], seg[3][31];
	for (int i = 0; i < 65; i++) pdu[i] = i;
	CHECK(pb_send(&l, pdu, 66, 504) && !pb_send(&l, pdu, 65, 504));
	CHECK(pb_next(&l, 504, seg[0]) == 31 && seg[0][7] == 8 && seg[0][9] == 65 && seg[0][10] == 0xfd);
	CHECK(pb_next(&l, 505, seg[1]) == 31 && seg[1][7] == 6);
	CHECK(pb_next(&l, 506, seg[2]) == 30 && seg[2][7] == 10);
	CHECK(!pb_next(&l, 1005, ad) && pb_next(&l, 1006, ad) == 31 && !memcmp(ad, seg[0], 31));
	ad[0] = 7; ad[7] = 1; ad[6] = 1;
	CHECK(!pb_receive(&l, ad, 8, 1007) && l.tx_len);
	ad[6] = 0;
	CHECK(!pb_receive(&l, ad, 8, 1008) && !l.tx_len && l.tx_num == 1);
	for (int i = 0; i < 3; i++) seg[i][6] = 0x80;
	seg[0][10] ^= 1;
	CHECK(!pb_receive(&l, seg[0], 31, 1010) && !pb_receive(&l, seg[1], 31, 1011));
	CHECK(!pb_receive(&l, seg[2], 30, 1012) && !pb_next(&l, 1013, ad));
	seg[0][10] ^= 1;
	CHECK(!pb_receive(&l, seg[0], 31, 1014) && !pb_receive(&l, seg[2], 30, 1015));
	CHECK(!pb_receive(&l, seg[0], 31, 1016) && pb_receive(&l, seg[1], 31, 1017) == 65);
	CHECK(!memcmp(l.rx, pdu, 65) && pb_next(&l, 1018, ad) == 8 && ad[6] == 0x80 && ad[7] == 1);
	CHECK(!pb_receive(&l, seg[1], 31, 1019) && pb_next(&l, 1020, ad) == 8);
	CHECK(pb_next(&l, 61017, ad) == 9 && ad[7] == 11 && ad[8] == 1);
	CHECK(pb_next(&l, 61200, ad) == 9 && pb_next(&l, 61400, ad) == 9 && l.state == PB_DONE);
	CHECK(!pb_next(&l, 62000, ad));
	return 0;
}

int main(void)
{
	struct { const char *name; int (*fn)(void); } tests[] = {
		{ "unsegmented regression", test_unsegmented },
		{ "cloud unicast reassignment during SAR", test_address_change },
		{ "two segments and partial ACK", test_two_segments_and_ack },
		{ "32 segments and group send", test_max_segments_and_group },
		{ "receive reassembly and ACK", test_receive_reassembly_and_ack },
		{ "group receive has no ACK", test_group_receive_has_no_ack },
		{ "invalid and incomplete SAR", test_invalid_and_incomplete },
		{ "multiple keys and AID collision", test_multiple_keys },
		{ "secure beacon and IV update", test_beacon_and_iv },
		{ "sequence exhaustion triggers IV update", test_iv_trigger },
		{ "key refresh phases", test_key_refresh_phases },
		{ "key refresh skip phase 2 and persistence", test_key_refresh_skip_and_persist },
		{ "key refresh independent NetKeys", test_key_refresh_multi_net },
		{ "PB-ADV scheduling, retry, FCS, reassembly, ACK and timeout", test_bearer },
	};
	for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
		if (tests[i].fn()) return 1;
		printf("ok: %s\n", tests[i].name);
	}
	printf("%zu mesh SAR tests passed\n", sizeof tests / sizeof tests[0]);
	return 0;
}
