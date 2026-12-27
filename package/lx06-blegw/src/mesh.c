/* Bluetooth Mesh node on the advertising bearer for lx06-blegw, see mesh.h. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "hci.h"
#include "mesh.h"
#include "pb_adv.h"
#include "meshcrypto.h"

#ifndef SEQ_FILE
#define SEQ_FILE "/data/lx06/mesh.seq"
#endif
#ifndef IV_FILE
#define IV_FILE "/data/lx06/mesh.iv"
#endif
#ifndef KR_FILE
#define KR_FILE "/data/lx06/mesh.kr"
#endif
#define SEQ_BLOCK 256
#define SEQ_START 0x200000	/* well above what the stock gateway used (0x2db4 + 0x8000 was still rejected) */
#define TX_TTL 7
/* each message is advertised this long at this interval (3 channels each time) */
int mesh_adv_ms = 150, mesh_adv_interval = 20, mesh_adv_kick = 20;
static long long tx_kick, last_secure_beacon_ms;
#define TX_QUEUE 40	/* 32 SAR segments plus short access/ACK messages */

unsigned mesh_n_pdu, mesh_n_nid, mesh_n_ok, mesh_n_beacon;

#define MAX_NETKEYS 8
#define MAX_APPKEYS 16

/* Mesh Profile 1.0.1 §3.11.4: each key index keeps the old/current key in slot 0 and, during
 * Key Refresh Phase 1/2, the new key in slot 1. Phase 3 promotes slot 1 and revokes slot 0. */
enum { KR_PHASE_0 = 0, KR_PHASE_1 = 1, KR_PHASE_2 = 2 };
struct net_ent {
	uint64_t id;
	struct mesh_netkeys k, new_k;
	int has_new, kr_phase, beacon_pending, used;
};
struct app_ent {
	uint64_t id, bind;
	uint8_t key[16], aid;
	uint8_t new_key[16], new_aid;
	int has_new, used;
};
struct key_state {
	struct net_ent nets[MAX_NETKEYS];
	struct app_ent apps[MAX_APPKEYS];
	uint64_t def_net, def_app;
	uint16_t addr;
	int def_net_i, def_app_i, nnet, napp;
	uint32_t iv;
	int iv_update;
	uint32_t iv_since;
};
static struct key_state K;

static struct mesh_cb CB;
struct seg;

static void duplicate_lower(const struct mesh_net *n, int net_i, int rssi);
static int queue_sar_ack(const struct seg *s);
static void address_changed(void);
static long long sar_maintenance(long long now);

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int hex16(const char *s, uint8_t out[16])
{
	if (!s || strlen(s) != 32) return -1;
	for (int i = 0; i < 16; i++)
		if (sscanf(s + 2 * i, "%2hhx", &out[i]) != 1) return -1;
	return 0;
}

static int id_of(const cJSON *j, uint64_t *out)
{
	if (cJSON_IsNumber(j)) {
		*out = (uint64_t)j->valuedouble;
		return 0;
	}
	if (!cJSON_IsString(j) || !j->valuestring[0]) return -1;
	char *end;
	unsigned long long v = strtoull(j->valuestring, &end, 16);
	if (*end) return -1;
	*out = (uint64_t)v;
	return 0;
}

static int net_find(uint64_t id)
{
	for (int i = 0; i < K.nnet; i++)
		if (K.nets[i].used && K.nets[i].id == id) return i;
	return -1;
}

static int app_find(uint64_t id, uint64_t bind)
{
	for (int i = 0; i < K.napp; i++)
		if (K.apps[i].used && K.apps[i].id == id && K.apps[i].bind == bind) return i;
	return -1;
}

static int net_add_raw(uint64_t id, const uint8_t raw[16])
{
	if (net_find(id) >= 0) return 0;
	if (K.nnet == MAX_NETKEYS) return -1;
	struct net_ent *n = &K.nets[K.nnet];
	memset(n, 0, sizeof *n);
	if (mesh_k2(raw, &n->k)) return -1;
	n->id = id;
	n->used = 1;
	K.nnet++;
	return 0;
}

static int app_add_raw(uint64_t id, uint64_t bind, const uint8_t raw[16])
{
	if (app_find(id, bind) >= 0) return 0;
	if (K.napp == MAX_APPKEYS) return -1;
	struct app_ent *a = &K.apps[K.napp];
	memset(a, 0, sizeof *a);
	a->id = id;
	a->bind = bind;
	memcpy(a->key, raw, 16);
	if (mesh_k4(a->key, &a->aid)) return -1;
	a->used = 1;
	K.napp++;
	return 0;
}

static void hex_str(const uint8_t key[16], char out[33])
{
	static const char h[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		out[2 * i] = h[key[i] >> 4];
		out[2 * i + 1] = h[key[i] & 15];
	}
	out[32] = 0;
}

/* Key Refresh state and both key slots survive a restart. The raw keys are only written to the private
 * state file (0600, same directory as mesh.iv); mesh_ctl.json keeps the current cloud document. */
static void kr_save(void)
{
	char tmp[300];
	snprintf(tmp, sizeof tmp, "%s.new", KR_FILE);
	mode_t old = umask(077);
	FILE *f = fopen(tmp, "w");
	umask(old);
	if (!f) return;
	int ok = 1;
	for (int i = 0; i < K.nnet && ok; i++) {
		const struct net_ent *n = &K.nets[i];
		if (!n->used) continue;
		char a[33], b[33];
		hex_str(n->k.net, a);
		if (n->has_new) hex_str(n->new_k.net, b);
		else strcpy(b, "-");
		if (fprintf(f, "n %llx %d %s %s\n", (unsigned long long)n->id, n->kr_phase, a, b) < 0) ok = 0;
	}
	for (int i = 0; i < K.napp && ok; i++) {
		const struct app_ent *a = &K.apps[i];
		if (!a->used) continue;
		char h1[33], h2[33];
		hex_str(a->key, h1);
		if (a->has_new) hex_str(a->new_key, h2);
		else strcpy(h2, "-");
		if (fprintf(f, "a %llx %llx %s %s\n", (unsigned long long)a->id, (unsigned long long)a->bind,
			    h1, h2) < 0) ok = 0;
	}
	if (ok && (fflush(f) || fsync(fileno(f)))) ok = 0;
	if (fclose(f) || !ok) { remove(tmp); return; }
	if (rename(tmp, KR_FILE)) remove(tmp);
}

static void kr_load(void)
{
	FILE *f = fopen(KR_FILE, "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof line, f)) {
		if (line[0] == 'n') {
			unsigned long long id;
			int phase;
			char a[40], b[40];
			if (sscanf(line + 1, "%llx %d %39s %39s", &id, &phase, a, b) != 4) continue;
			uint8_t raw[16];
			if (hex16(a, raw)) continue;
			int i = net_find((uint64_t)id);
			if (i < 0) {
				if (net_add_raw((uint64_t)id, raw)) continue;
				i = net_find((uint64_t)id);
			} else if (mesh_k2(raw, &K.nets[i].k)) {
				continue;
			}
			struct net_ent *n = &K.nets[i];
			memset(n->new_k.net, 0, sizeof n->new_k);
			n->has_new = 0;
			n->kr_phase = KR_PHASE_0;
			if (strcmp(b, "-") && !hex16(b, raw) && !mesh_k2(raw, &n->new_k)) {
				n->has_new = 1;
				n->kr_phase = phase == KR_PHASE_2 ? KR_PHASE_2 : KR_PHASE_1;
			}
		} else if (line[0] == 'a') {
			unsigned long long id, bind;
			char a[40], b[40];
			if (sscanf(line + 1, "%llx %llx %39s %39s", &id, &bind, a, b) != 4) continue;
			uint8_t raw[16];
			if (hex16(a, raw)) continue;
			int i = app_find((uint64_t)id, (uint64_t)bind);
			if (i < 0) {
				if (app_add_raw((uint64_t)id, (uint64_t)bind, raw)) continue;
				i = app_find((uint64_t)id, (uint64_t)bind);
			} else {
				memcpy(K.apps[i].key, raw, 16);
				if (mesh_k4(K.apps[i].key, &K.apps[i].aid)) continue;
			}
			struct app_ent *ap = &K.apps[i];
			ap->has_new = 0;
			if (strcmp(b, "-") && !hex16(b, raw)) {
				memcpy(ap->new_key, raw, 16);
				if (!mesh_k4(ap->new_key, &ap->new_aid)) ap->has_new = 1;
			}
		}
	}
	fclose(f);
}

static uint32_t tx_iv(void) { return K.iv_update && K.iv > 0 ? K.iv - 1 : K.iv; }
static int net_new_active(const struct net_ent *n)
{
	return n->has_new && (n->kr_phase == KR_PHASE_1 || n->kr_phase == KR_PHASE_2);
}
static const struct mesh_netkeys *net_tx_keys(int net_i)
{
	const struct net_ent *n = &K.nets[net_i];
	return n->kr_phase == KR_PHASE_2 && n->has_new ? &n->new_k : &n->k;
}
static int kr_flag_default(void)
{
	return K.def_net_i >= 0 && K.def_net_i < K.nnet && K.nets[K.def_net_i].used &&
	       K.nets[K.def_net_i].kr_phase == KR_PHASE_2;
}

static void iv_save(void)
{
	char tmp[300];
	snprintf(tmp, sizeof tmp, "%s.new", IV_FILE);
	mode_t old = umask(077);
	FILE *f = fopen(tmp, "w");
	umask(old);
	if (!f) return;
	int ok = fprintf(f, "%u %d %d %u\n", K.iv, K.iv_update, kr_flag_default(), K.iv_since) > 0 &&
		 fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0;
	if (ok) rename(tmp, IV_FILE);
	else remove(tmp);
}

static void iv_load(uint32_t cloud_iv)
{
	FILE *f = fopen(IV_FILE, "r");
	unsigned iv = 0, since = 0;
	int upd = 0, kr = 0;
	if (f) {
		if (fscanf(f, "%u %d %d %u", &iv, &upd, &kr, &since) == 4 && iv >= cloud_iv) {
			K.iv = iv;
			K.iv_update = upd != 0;
			K.iv_since = since;
		}
		fclose(f);
	}
	if (K.iv_update && K.iv == 0) K.iv_update = 0;
}

static void iv_apply(int flags, uint32_t iv)
{
	uint32_t old_iv = K.iv;
	int old_upd = K.iv_update;
	int upd = (flags & 2) != 0;
	uint32_t now = (uint32_t)time(NULL);
	if (iv > K.iv) {
		/* Normal update advances by one; a larger authenticated gap is IV Index Recovery. */
		K.iv = iv;
		K.iv_update = upd;
		K.iv_since = now;
	} else if (iv == K.iv) {
		if (upd && !K.iv_update) { K.iv_update = 1; K.iv_since = now; }
		if (!upd && K.iv_update) { K.iv_update = 0; K.iv_since = now; }
	}
	/* A lower authenticated IV never makes a running node regress. */
	if (K.iv != old_iv || K.iv_update != old_upd) iv_save();
}

int mesh_iv_update(void) { return K.iv_update; }
int mesh_key_refresh(void) { return kr_flag_default(); }
void mesh_iv_state(int *update, int *refresh) { *update = K.iv_update; *refresh = kr_flag_default(); }

int mesh_key_refresh_phase_get(uint64_t net_id)
{
	int i = net_find(net_id);
	return i < 0 ? -1 : K.nets[i].kr_phase;
}

int mesh_key_refresh_phase(void)
{
	return K.def_net_i >= 0 && K.def_net_i < K.nnet && K.nets[K.def_net_i].used ? K.nets[K.def_net_i].kr_phase : 0;
}

static void net_enter_phase2(struct net_ent *n)
{
	if (n->kr_phase != KR_PHASE_1 || !n->has_new) return;
	n->kr_phase = KR_PHASE_2;
	n->beacon_pending = 1;
	kr_save();
	iv_save();
}

static void net_revoke_old(struct net_ent *n)
{
	if (n->kr_phase == KR_PHASE_0) return;
	uint64_t id = n->id;
	if (n->has_new) {
		n->k = n->new_k;
		memset(&n->new_k, 0, sizeof n->new_k);
		n->has_new = 0;
		for (int i = 0; i < K.napp; i++) {
			struct app_ent *a = &K.apps[i];
			if (!a->used || !a->has_new || a->bind != id) continue;
			memcpy(a->key, a->new_key, 16);
			a->aid = a->new_aid;
			a->has_new = 0;
			memset(a->new_key, 0, sizeof a->new_key);
		}
	}
	n->kr_phase = KR_PHASE_0;
	n->beacon_pending = 1;
	kr_save();
	iv_save();
}

/* Config Key Refresh Phase Set transitions (Mesh Profile 1.0.1 Table 4.31). */
int mesh_key_refresh_phase_set(uint64_t net_id, int transition)
{
	int i = net_find(net_id);
	if (i < 0) return -1;
	struct net_ent *n = &K.nets[i];
	switch (n->kr_phase) {
	case KR_PHASE_0:
		return transition == 3 ? 0 : -1;
	case KR_PHASE_1:
		if (!n->has_new) return -1;
		if (transition == 2) { net_enter_phase2(n); return 0; }
		if (transition == 3) { net_revoke_old(n); return 0; }
		return -1;
	case KR_PHASE_2:
		if (transition == 2) return 0;
		if (transition == 3) { net_revoke_old(n); return 0; }
		return -1;
	}
	return -1;
}

static void iv_start_update(void)
{
	if (K.iv_update || K.iv == 0xffffffff) return;
	K.iv++;
	K.iv_update = 1;
	K.iv_since = (uint32_t)time(NULL);
	iv_save();
}

static void iv_expire(void)
{
	if (K.iv_update && K.iv_since && (uint32_t)time(NULL) - K.iv_since >= 96u * 3600u) {
		K.iv_update = 0;
		K.iv_since = (uint32_t)time(NULL);
		iv_save();
	}
}

/* Config NetKey Update: in normal operation a different value starts Phase 1; in Phase 1 only the
 * same new value is accepted; in Phase 2 the key cannot be updated. */
static int net_update_key(uint64_t id, const char *hex)
{
	uint8_t raw[16];
	if (hex16(hex, raw)) return -1;
	int i = net_find(id);
	if (i < 0) return net_add_raw(id, raw);
	struct net_ent *n = &K.nets[i];
	if (!memcmp(n->k.net, raw, 16)) return 0;
	if (n->has_new && !memcmp(n->new_k.net, raw, 16)) return 0;
	if (n->kr_phase != KR_PHASE_0) return -1;
	struct mesh_netkeys nk;
	if (mesh_k2(raw, &nk)) return -1;
	n->new_k = nk;
	n->has_new = 1;
	n->kr_phase = KR_PHASE_1;
	return 0;
}

/* Config AppKey Update: only valid in Phase 1 of the associated NetKey; a new AppKey index is an add. */
static int app_update_key(uint64_t id, uint64_t bind, const char *hex)
{
	uint8_t raw[16];
	if (hex16(hex, raw)) return -1;
	int i = app_find(id, bind);
	if (i < 0) return app_add_raw(id, bind, raw);
	struct app_ent *a = &K.apps[i];
	if (!memcmp(a->key, raw, 16)) return 0;
	if (a->has_new && !memcmp(a->new_key, raw, 16)) return 0;
	int ni = net_find(bind);
	if (ni < 0 || K.nets[ni].kr_phase != KR_PHASE_1) return -1;
	uint8_t aid;
	if (mesh_k4(raw, &aid)) return -1;
	memcpy(a->new_key, raw, 16);
	a->new_aid = aid;
	a->has_new = 1;
	return 0;
}

uint16_t mesh_own_addr(void) { return K.addr ? K.addr : MESH_OWN_ADDR; }

int mesh_set_keys(const cJSON *j)
{
	if (!j) return -1;
	const cJSON *r = cJSON_GetObjectItem(j, "result");
	if (!r) r = j;
	if (!cJSON_IsObject(r)) return -1;
	const cJSON *addr = cJSON_GetObjectItem(r, "uni_address");
	if (addr && (!cJSON_IsNumber(addr) || addr->valueint < 1 || addr->valueint > 0x7fff ||
		     addr->valuedouble != addr->valueint)) return -1;
	if (K.nnet == 0 && K.napp == 0) kr_load();
	struct key_state saved = K;
	const cJSON *pn = cJSON_GetObjectItem(r, "primary_netkey");
	const cJSON *ca = cJSON_GetObjectItem(r, "ctl_appkey");
	const char *pn_key = cJSON_GetStringValue(cJSON_GetObjectItem(pn, "key"));
	const char *ca_key = cJSON_GetStringValue(cJSON_GetObjectItem(ca, "key"));
	if (!pn_key || !ca_key) return -1;
	uint64_t nid = 0, aid = 0, bind;
	if (id_of(cJSON_GetObjectItem(pn, "id"), &nid)) nid = 0;
	if (id_of(cJSON_GetObjectItem(ca, "id"), &aid)) aid = 0;
	bind = nid;
	if (id_of(cJSON_GetObjectItem(ca, "bind_id"), &bind)) bind = nid;
	if (net_update_key(nid, pn_key)) { K = saved; return -1; }
	const cJSON *x;
	/* all NetKeys first: AppKey updates in the same cloud document see Phase 1 */
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(r, "netkey_list")) {
		uint64_t kid = 0;
		if (id_of(cJSON_GetObjectItem(x, "id"), &kid)) continue;
		const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(x, "key"));
		if (!key) { K = saved; return -1; }
		if (net_update_key(kid, key)) { K = saved; return -1; }
	}
	if (app_update_key(aid, bind, ca_key)) { K = saved; return -1; }
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(r, "appkey_list")) {
		uint64_t kid = 0, kb = nid;
		if (id_of(cJSON_GetObjectItem(x, "id"), &kid)) continue;
		if (id_of(cJSON_GetObjectItem(x, "bind_id"), &kb)) kb = nid;
		const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(x, "key"));
		if (!key) { K = saved; return -1; }
		if (app_update_key(kid, kb, key)) { K = saved; return -1; }
	}
	K.def_net = nid;
	K.def_app = aid;
	K.def_net_i = net_find(nid);
	K.def_app_i = app_find(aid, bind);
	if (K.def_net_i < 0 || K.def_app_i < 0) { K = saved; return -1; }
	/* the cloud sends the IV index as a hex string ("00000000") */
	const cJSON *iv = cJSON_GetObjectItem(r, "iv_index");
	uint32_t cloud_iv = cJSON_IsNumber(iv) ? (uint32_t)iv->valuedouble
			    : cJSON_IsString(iv) ? (uint32_t)strtoul(iv->valuestring, NULL, 16) : 0;
	if (K.iv == 0 && !K.iv_update && !K.iv_since) {
		K.iv = cloud_iv;
		iv_load(cloud_iv);
	} else if (cloud_iv > K.iv) {
		K.iv = cloud_iv;
		K.iv_update = 0;
		K.iv_since = (uint32_t)time(NULL);
		iv_save();
	}
	if (addr && addr->valueint != mesh_own_addr()) {
		K.addr = (uint16_t)addr->valueint;
		address_changed();
	}
	kr_save();
	return mesh_have_keys() ? 0 : -1;
}

/* what a newly provisioned node needs: the primary NetKey as currently transmitted, its index (the cloud id,
 * 12 bits), flags (stock: IV Update only, 0x02) and the IV Index */
int mesh_prov_net(uint8_t key[16], uint16_t *idx, uint8_t *flags, uint32_t *iv)
{
	if (!mesh_have_keys()) return -1;
	memcpy(key, net_tx_keys(K.def_net_i)->net, 16);
	*idx = (uint16_t)(K.def_net & 0xfff);
	*flags = K.iv_update ? 2 : 0;
	*iv = K.iv;
	return 0;
}

int mesh_have_keys(void) { return K.def_net_i >= 0 && K.def_net_i < K.nnet && K.def_app_i >= 0 && K.def_app_i < K.napp; }
void mesh_key_counts(int *nets, int *apps) { *nets = K.nnet; *apps = K.napp; }
uint32_t mesh_iv(void) { return K.iv; }
void mesh_set_cb(const struct mesh_cb *cb) { CB = *cb; }

/* ---- receive ---- */

/* duplicate filter: relays and retransmissions repeat every PDU; source, sequence and IV all matter */
static struct { uint16_t src; uint32_t seq, iv; int used; } seen[256];
static unsigned seen_at;
static int seen_before(uint16_t src, uint32_t seq, uint32_t iv)
{
	for (unsigned i = 0; i < 256; i++)
		if (seen[i].used && seen[i].src == src && seen[i].seq == seq && seen[i].iv == iv) return 1;
	unsigned i = seen_at++ % 256;
	seen[i].src = src;
	seen[i].seq = seq;
	seen[i].iv = iv;
	seen[i].used = 1;
	return 0;
}

struct seg {
	uint16_t src, dst, seqzero;
	uint32_t seq0, iv;
	int net_i, segn, akf, szmic, aid, complete, ttl;
	uint32_t got;
	uint8_t data[32 * 12];
	size_t last_len;
	int used;
	long long t, ack_next;
};
static struct seg segs[8];

#define SAR_RETRY_MS 500
#define SAR_TIMEOUT_MS 5000
#define SAR_TX_ROUNDS 5
struct sar_tx {
	int used, segn, initial, round, net_i;
	uint16_t dst, seqzero;
	uint32_t seq0, ack;
	long long deadline, next_retry;
	struct { uint8_t ad[31]; size_t len; } pdu[32];
};
static struct sar_tx SAR;

static void deliver(const struct mesh_net *n, uint32_t seq, int akf, const uint8_t *p, size_t len, int rssi)
{
	struct mesh_rx m = { .src = n->src, .dst = n->dst, .seq = seq, .ttl = n->ttl, .rssi = rssi, .akf = akf };
	if (akf && len) {
		m.oplen = (p[0] & 0x80) == 0 ? 1 : (p[0] & 0x40) == 0 ? 2 : 3;
		if (len < (size_t)m.oplen) return;
		for (int i = 0; i < m.oplen; i++) m.opcode = m.opcode << 8 | p[i];
		m.params = p + m.oplen;
		m.len = len - (size_t)m.oplen;
	} else {
		m.params = p;
		m.len = len;
	}
	if (CB.access) CB.access(CB.ctx, &m);
}

static void upper(const struct mesh_net *n, uint32_t seq, int akf, int szmic, const uint8_t *p, size_t len,
		  int rssi, int net_i, int aid)
{
	uint8_t out[384];
	if (!akf) { deliver(n, seq, 0, p, len, rssi); return; }	/* device key: not ours to read */
	int ni_ok = net_i >= 0 && net_i < K.nnet;
	uint64_t net_id = ni_ok ? K.nets[net_i].id : UINT64_MAX;
	int new_active = ni_ok && net_new_active(&K.nets[net_i]);
	for (int i = 0; i < K.napp; i++) {
		const struct app_ent *a = &K.apps[i];
		if (!a->used || a->bind != net_id) continue;
		for (int slot = 0; slot < (a->has_new && new_active ? 2 : 1); slot++) {
			uint8_t slot_aid = slot ? a->new_aid : a->aid;
			const uint8_t *key = slot ? a->new_key : a->key;
			if (slot_aid != aid) continue;
			int l = mesh_app_decrypt(key, szmic, seq, n->src, n->dst, n->iv, p, len, out);
			if (l >= 0) {
				deliver(n, seq, 1, out, (size_t)l, rssi);
				return;
			}
		}
	}
}

static int group_addr(uint16_t dst) { return (dst & 0xc000) == 0xc000; }

static void tx_segment_ack(const struct mesh_net *n, int net_i)
{
	const uint8_t *t = n->transport;
	if (!SAR.used || n->len != 7 || t[0] || (t[1] & 0x80) || (t[2] & 3) || n->dst != mesh_own_addr() ||
	    n->src != SAR.dst || net_i != SAR.net_i)
		return;
	uint16_t seqzero = (uint16_t)((t[1] & 0x7f) << 6 | t[2] >> 2);
	if (seqzero != SAR.seqzero) return;
	uint32_t block = (uint32_t)t[3] << 24 | (uint32_t)t[4] << 16 | (uint32_t)t[5] << 8 | t[6];
	SAR.ack |= block;
}

static void duplicate_lower(const struct mesh_net *n, int net_i, int rssi)
{
	const uint8_t *t = n->transport;
	if (n->ctl || n->len < 5 || !(t[0] & 0x80)) return;
	uint16_t seqzero = (uint16_t)((t[1] & 0x7f) << 6 | t[2] >> 2);
	for (int i = 0; i < 8; i++)
		if (segs[i].used && segs[i].net_i == net_i && segs[i].src == n->src && segs[i].dst == n->dst &&
		    segs[i].iv == n->iv && segs[i].seqzero == seqzero) {
			queue_sar_ack(&segs[i]);	/* an earlier ACK may have been lost; never deliver twice */
			return;
		}
	(void)rssi;
}

static int app_candidates(int net_i, int aid)
{
	int n = 0;
	if (net_i < 0 || net_i >= K.nnet) return 0;
	int new_active = net_new_active(&K.nets[net_i]);
	for (int i = 0; i < K.napp; i++) {
		const struct app_ent *a = &K.apps[i];
		if (!a->used || a->bind != K.nets[net_i].id) continue;
		if (a->aid == aid) n++;
		if (a->has_new && new_active && a->new_aid == aid) n++;
	}
	return n;
}

static void lower(const struct mesh_net *n, int rssi, int net_i)
{
	const uint8_t *t = n->transport;
	if (!n->len) return;
	if (n->ctl) { tx_segment_ack(n, net_i); return; }
	int seg = t[0] >> 7, akf = t[0] >> 6 & 1, aid = t[0] & 0x3f;
	if (akf && !app_candidates(net_i, aid)) return;
	if (!seg) { upper(n, n->seq, akf, 0, t + 1, n->len - 1, rssi, net_i, aid); return; }
	if (n->len < 5) return;
	int szmic = t[1] >> 7;
	uint16_t seqzero = (uint16_t)((t[1] & 0x7f) << 6 | t[2] >> 2);
	int sego = (t[2] & 3) << 3 | t[3] >> 5, segn = t[3] & 0x1f;
	size_t sl = n->len - 4;
	if (sego > segn || sego >= 32 || !sl || sl > 12 || (sego < segn && sl != 12)) return;
	long long now = now_ms();
	struct seg *s = NULL;
	for (int i = 0; i < 8; i++)
		if (segs[i].used && segs[i].src == n->src && segs[i].seqzero == seqzero) s = &segs[i];
	if (s && (s->dst != n->dst || s->iv != n->iv || s->net_i != net_i || s->segn != segn || s->akf != akf ||
		  s->szmic != szmic || s->aid != aid))
		return;
	if (!s) {
		for (int i = 0; i < 8 && !s; i++)
			if (!segs[i].used || now - segs[i].t > 10000) s = &segs[i];
		if (!s) s = &segs[n->seq % 8];
		memset(s, 0, sizeof *s);
		s->used = 1;
		s->src = n->src;
		s->dst = n->dst;
		s->iv = n->iv;
		s->net_i = net_i;
		s->seqzero = seqzero;
		s->segn = segn;
		s->akf = akf;
		s->szmic = szmic;
		s->aid = aid;
		s->ttl = n->ttl;
		s->t = now;
		s->ack_next = now + SAR_RETRY_MS;
		uint32_t seq0 = (n->seq & ~0x1fffu) | seqzero;	/* SeqAuth: the first segment's sequence */
		if (seq0 > n->seq) seq0 = (seq0 - 0x2000) & 0xffffff;
		s->seq0 = seq0;
	}
	if (s->complete) { queue_sar_ack(s); return; }
	if (n->seq != ((s->seq0 + sego) & 0xffffff)) return;
	if ((s->got & (1u << sego))) { queue_sar_ack(s); return; }
	if (sego == s->segn && s->last_len && s->last_len != sl) return;
	memcpy(s->data + 12 * sego, t + 4, sl);
	if (sego == s->segn) s->last_len = sl;
	s->got |= 1u << sego;
	uint32_t mask = s->segn == 31 ? 0xffffffffu : (1u << (s->segn + 1)) - 1;
	if (s->got == mask && s->last_len) {
		s->complete = 1;
		queue_sar_ack(s);
		struct mesh_net m = *n;
		m.dst = s->dst;
		m.iv = s->iv;
		upper(&m, s->seq0, s->akf, s->szmic, s->data, 12 * (size_t)s->segn + s->last_len, rssi, net_i, aid);
	}
}

void mesh_on_adv(void *ctx, const struct hci_adv *a)
{
	(void)ctx;
	int mesh = 0;
	for (size_t off = 0; off + 1 < a->len;) {
		size_t l = a->data[off];
		if (!l || off + 1 + l > a->len) break;
		uint8_t type = a->data[off + 1];
		const uint8_t *d = a->data + off + 2;
		size_t dl = l - 1;
		if (type == 0x2a && K.nnet > 0) {
			struct mesh_net n;
			mesh = 1;
			mesh_n_pdu++;
			int nid_match = 0, decoded = 0;
			for (int i = 0; i < K.nnet && !decoded; i++) {
				struct net_ent *ne = &K.nets[i];
				if (!ne->used) continue;
				int slots = net_new_active(ne) ? 2 : 1;
				for (int slot = 0; slot < slots && !decoded; slot++) {
					const struct mesh_netkeys *nk = slot ? &ne->new_k : &ne->k;
					if (!dl || (d[0] & 0x7f) != nk->nid) continue;
					nid_match = 1;
					if (mesh_net_decode(nk, K.iv, d, dl, &n)) continue;
					decoded = 1;
					mesh_n_ok++;
					if (!seen_before(n.src, n.seq, n.iv)) lower(&n, a->rssi, i);
					else duplicate_lower(&n, i, a->rssi);
				}
			}
			if (nid_match) mesh_n_nid++;
		} else if (type == 0x2b) {
			mesh = 1;
			int flags = 0;
			uint32_t iv = 0;
			for (int i = 0; i < K.nnet; i++) {
				struct net_ent *ne = &K.nets[i];
				if (!ne->used) continue;
				int auth = 0, new_key = 0;
				if (ne->kr_phase == KR_PHASE_2) {
					/* in Phase 2 only beacons secured with the new NetKey are accepted */
					if (ne->has_new && !mesh_beacon_verify(ne->new_k.net, d, dl, &flags, &iv)) {
						auth = 1;
						new_key = 1;
					}
				} else if (ne->kr_phase == KR_PHASE_1) {
					if (ne->has_new && !mesh_beacon_verify(ne->new_k.net, d, dl, &flags, &iv)) {
						auth = 1;
						new_key = 1;
					} else if (!mesh_beacon_verify(ne->k.net, d, dl, &flags, &iv)) {
						auth = 1;
					}
				} else if (!mesh_beacon_verify(ne->k.net, d, dl, &flags, &iv)) {
					auth = 1;
				}
				if (!auth) continue;
				mesh_n_beacon++;
				if (new_key) {
					if (ne->kr_phase == KR_PHASE_1) {
						if (flags & 1) net_enter_phase2(ne);
						else net_revoke_old(ne);
					} else if (ne->kr_phase == KR_PHASE_2 && !(flags & 1)) {
						net_revoke_old(ne);
					}
				}
				iv_apply(flags, iv);
				if (CB.beacon) CB.beacon(CB.ctx, flags, iv);
				break;
			}
		}
		off += 1 + l;
	}
	if (!mesh && CB.other_adv) CB.other_adv(CB.ctx, a);
}

/* ---- send ---- */

static uint32_t seq_next, seq_limit;

/* sequence numbers must never repeat for our address: reserve blocks on disk before using them */
static int seq_take(uint32_t *out)
{
	if (seq_next >= seq_limit) {
		if (!seq_limit) {
			FILE *f = fopen(SEQ_FILE, "r");
			unsigned long v = SEQ_START;
			if (f) {
				if (fscanf(f, "%lu", &v) != 1) v = SEQ_START;
				fclose(f);
			}
			seq_next = v < SEQ_START ? SEQ_START : (uint32_t)v;
		}
		uint32_t lim = seq_next + SEQ_BLOCK;
		FILE *f = fopen(SEQ_FILE ".new", "w");
		if (!f || fprintf(f, "%u\n", lim) < 0 || fflush(f) || fsync(fileno(f)) || fclose(f) ||
		    rename(SEQ_FILE ".new", SEQ_FILE)) {
			if (f) fclose(f);
			fprintf(stderr, "blegw: cannot store the sequence number\n");
			return -1;
		}
		seq_limit = lim;
	}
	if (seq_next >= 0xfff000 && !K.iv_update) iv_start_update();
	if (seq_next >= 0xffffff) { fprintf(stderr, "blegw: sequence numbers exhausted while IV update is in progress\n"); return -1; }
	*out = seq_next++;
	return 0;
}

static struct { uint8_t ad[31]; size_t len; int sar; } txq[TX_QUEUE];
static int tx_head, tx_count;
static long long tx_until;	/* advertising the head until then (0 = idle) */

/* Frames already encoded with the old source cannot be reused. Let the next tick
 * stop the active advertisement, if any. Never rewind the sequence reservation. */
static void address_changed(void)
{
	memset(&SAR, 0, sizeof SAR);
	memset(segs, 0, sizeof segs);
	tx_count = tx_until != 0;
	if (tx_until) {
		txq[tx_head].sar = 0; /* popping the old frame must not advance a new SAR */
		tx_until = 1;
	}
}

static int tx_enqueue(const uint8_t *ad, size_t len, int sar)
{
	if (tx_count == TX_QUEUE) return -1;
	int slot = (tx_head + tx_count++) % TX_QUEUE;
	memcpy(txq[slot].ad, ad, len);
	txq[slot].len = len;
	txq[slot].sar = sar;
	return 0;
}

/* Admit at most one PB-ADV frame, only when ordinary traffic has drained.
 * Never leave stale retries behind an in-flight SAR transaction. */
int mesh_pb_tick(struct pb_link *link, long long now)
{
	if (tx_count) return -1;
	uint8_t ad[31];
	size_t n = pb_next(link, now, ad);
	if (n) return tx_enqueue(ad, n, 0);
	if (link->state == PB_IDLE || link->state == PB_DONE) return -1;
	long long due = link->state == PB_OPEN && !link->tx_len ? link->deadline : link->due;
	return due <= now ? 0 : (int)(due - now);
}

static void tx_pop(void)
{
	if (txq[tx_head].sar && SAR.initial > 0 && !--SAR.initial) {	/* all aired: only now can it be answered */
		long long now = now_ms();
		SAR.next_retry = now + SAR_RETRY_MS;
		if (!SAR.round) SAR.deadline = now + SAR_TIMEOUT_MS;
	}
	tx_head = (tx_head + 1) % TX_QUEUE;
	tx_count--;
}

static int queue_sar_ack(const struct seg *s)
{
	if (!s || s->dst != mesh_own_addr() || tx_count == TX_QUEUE || s->net_i < 0 || s->net_i >= K.nnet) return -1;
	uint8_t pdu[31];
	struct mesh_net n = { .ctl = 1, .ttl = s->ttl ? TX_TTL : 0, .src = mesh_own_addr(), .dst = s->src, .iv = s->iv };
	if (seq_take(&n.seq)) return -1;
	n.transport[0] = 0;
	n.transport[1] = (uint8_t)((s->seqzero >> 6) & 0x7f);
	n.transport[2] = (uint8_t)((s->seqzero & 0x3f) << 2);
	n.transport[3] = (uint8_t)(s->got >> 24);
	n.transport[4] = (uint8_t)(s->got >> 16);
	n.transport[5] = (uint8_t)(s->got >> 8);
	n.transport[6] = (uint8_t)s->got;
	n.len = 7;
	const struct mesh_netkeys *nk = net_tx_keys(s->net_i);
	int pl = mesh_net_encode(nk, &n, pdu + 2, sizeof pdu - 2);
	if (pl < 0 || pl + 2 > 31) return -1;
	pdu[0] = (uint8_t)(pl + 1);
	pdu[1] = 0x2a;
	if (tx_enqueue(pdu, (size_t)pl + 2, 0)) return -1;
	seen_before(n.src, n.seq, n.iv);
	return 0;
}

static int pair_keys(uint64_t net_id, uint64_t app_id, int *net_i, int *app_i)
{
	*net_i = net_id == MESH_KEY_DEFAULT ? K.def_net_i : net_find(net_id);
	if (*net_i < 0 || *net_i >= K.nnet || !K.nets[*net_i].used) return -1;
	if (app_id == MESH_KEY_DEFAULT) {
		*app_i = K.def_app_i;
		if (*app_i < 0) return -1;
	} else {
		*app_i = app_find(app_id, K.nets[*net_i].id);
		if (*app_i < 0) return -1;
	}
	if (*app_i >= K.napp || !K.apps[*app_i].used) return -1;
	return 0;
}

int mesh_send_keys(uint16_t dst, const uint8_t *msg, size_t len, uint64_t net_id, uint64_t app_id)
{
	uint8_t up[384], pdu[31];
	int ni = -1, ai = -1;
	if (pair_keys(net_id, app_id, &ni, &ai)) return -1;
	const struct mesh_netkeys *nk = net_tx_keys(ni);
	const struct app_ent *ae = &K.apps[ai];
	const uint8_t *akey = ae->key;
	uint8_t aid = ae->aid;
	if (K.nets[ni].kr_phase == KR_PHASE_2 && ae->has_new) {
		akey = ae->new_key;
		aid = ae->new_aid;
	}
	struct mesh_net n = { .ctl = 0, .ttl = TX_TTL, .src = mesh_own_addr(), .dst = dst, .iv = tx_iv() };
	if (!len || len > 380) return -1;
	if (len <= 11) {
		if (tx_count == TX_QUEUE || seq_take(&n.seq)) return -1;
		int ul = mesh_app_encrypt(akey, 0, n.seq, n.src, dst, n.iv, msg, len, up);
		if (ul < 0) return -1;
		n.transport[0] = (uint8_t)(0x40 | aid);	/* SEG 0, AKF 1 */
		memcpy(n.transport + 1, up, (size_t)ul);
		n.len = 1 + (size_t)ul;
		int pl = mesh_net_encode(nk, &n, pdu + 2, sizeof pdu - 2);
		if (pl < 0 || pl + 2 > 31) return -1;
		pdu[0] = (uint8_t)(pl + 1);
		pdu[1] = 0x2a;
		if (tx_enqueue(pdu, (size_t)pl + 2, 0)) return -1;
		seen_before(n.src, n.seq, n.iv);
		return 0;
	}
	if (SAR.used || seq_take(&n.seq)) return -1;
	uint32_t seq0 = n.seq;
	int ul = mesh_app_encrypt(akey, 0, seq0, n.src, dst, n.iv, msg, len, up);
	if (ul < 0) return -1;
	int segn = (ul + 11) / 12 - 1;
	if (segn > 31 || segn + 1 > TX_QUEUE - tx_count) return -1;
	struct sar_tx s = { .used = 1, .segn = segn, .net_i = ni, .dst = dst, .seqzero = seq0 & 0x1fff, .seq0 = seq0,
		.deadline = now_ms() + SAR_TIMEOUT_MS, .next_retry = now_ms() + SAR_RETRY_MS };
	for (int sego = 0; sego <= segn; sego++) {
		size_t off = 12 * (size_t)sego, chunk = (size_t)ul - off;
		if (chunk > 12) chunk = 12;
		n.seq = seq0 + (uint32_t)sego;
		n.transport[0] = (uint8_t)(0xc0 | aid);
		n.transport[1] = (uint8_t)((seq0 >> 6) & 0x7f);	/* SZMIC 0, SeqZero high 7 bits */
		n.transport[2] = (uint8_t)((seq0 & 0x3f) << 2 | sego >> 3);
		n.transport[3] = (uint8_t)((sego & 7) << 5 | segn);
		memcpy(n.transport + 4, up + off, chunk);
		n.len = 4 + chunk;
		int pl = mesh_net_encode(nk, &n, pdu + 2, sizeof pdu - 2);
		if (pl < 0 || pl + 2 > 31) return -1;
		pdu[0] = (uint8_t)(pl + 1);
		pdu[1] = 0x2a;
		memcpy(s.pdu[sego].ad, pdu, (size_t)pl + 2);
		s.pdu[sego].len = (size_t)pl + 2;
		seen_before(n.src, n.seq, n.iv);
	}
	SAR = s;
	for (int sego = 0; sego <= segn; sego++)
		if (tx_enqueue(SAR.pdu[sego].ad, SAR.pdu[sego].len, 1)) { SAR.used = 0; return -1; }
	SAR.initial = segn + 1;
	return 0;
}

int mesh_idle(void)
{
	return !tx_count;
}

int mesh_send(uint16_t dst, const uint8_t *msg, size_t len)
{
	return mesh_send_keys(dst, msg, len, MESH_KEY_DEFAULT, MESH_KEY_DEFAULT);
}

static void due_min(long long *next, long long value)
{
	if (*next < 0 || value < *next) *next = value;
}

static long long sar_maintenance(long long now)
{
	long long next = -1;
	if (SAR.used && !SAR.initial) {
		uint32_t mask = SAR.segn == 31 ? 0xffffffffu : (1u << (SAR.segn + 1)) - 1;
		if (group_addr(SAR.dst) || SAR.ack == mask) {
			SAR.used = 0;
		} else if (now >= SAR.deadline || SAR.round >= SAR_TX_ROUNDS) {
			SAR.used = 0;
		} else if (now >= SAR.next_retry) {
			int queued = 0;
			for (int i = 0; i <= SAR.segn; i++) {
				if (SAR.ack & (1u << i)) continue;
				if (tx_enqueue(SAR.pdu[i].ad, SAR.pdu[i].len, 1)) break;
				queued++;
			}
			if (queued) {
				SAR.initial = queued;
				SAR.round++;
				SAR.next_retry = now + SAR_RETRY_MS;
			} else {
				SAR.next_retry = now + 100;
			}
		}
		if (SAR.used) {
			due_min(&next, SAR.next_retry);
			due_min(&next, SAR.deadline);
		}
	}
	for (int i = 0; i < 8; i++) {
		struct seg *s = &segs[i];
		if (!s->used) continue;
		if (now - s->t > 10000) { s->used = 0; continue; }
		if (!s->complete && s->dst == mesh_own_addr() && now >= s->ack_next) {
			queue_sar_ack(s);
			s->ack_next = now + SAR_RETRY_MS;
		}
		due_min(&next, s->t + 10000);
		if (!s->complete && s->dst == mesh_own_addr()) due_min(&next, s->ack_next);
	}
	return next;
}

static int queue_secure_beacon(int net_i)
{
	const struct net_ent *ne = &K.nets[net_i];
	if (!ne->used || tx_count == TX_QUEUE) return -1;
	int kr = ne->kr_phase == KR_PHASE_2 && ne->has_new;
	const uint8_t *raw = kr ? ne->new_k.net : ne->k.net;
	int flags = (kr ? 1 : 0) | (K.iv_update ? 2 : 0);
	uint8_t bcn[22], ad[24];
	if (mesh_beacon_build(raw, flags, K.iv, bcn)) return -1;
	ad[0] = 23;
	ad[1] = 0x2b;
	memcpy(ad + 2, bcn, 22);
	return tx_enqueue(ad, 24, 0);
}

int mesh_tick(struct hci *h)
{
	long long now = now_ms();
	iv_expire();
	if (K.nnet) {
		int sent = 0;
		for (int i = 0; i < K.nnet; i++) {
			struct net_ent *ne = &K.nets[i];
			if (!ne->used || !ne->beacon_pending) continue;
			if (!queue_secure_beacon(i)) ne->beacon_pending = 0;
			sent = 1;
		}
		if (sent) last_secure_beacon_ms = now;
		if (now - last_secure_beacon_ms >= 10000) {
			int need = K.iv_update;
			for (int i = 0; i < K.nnet; i++)
				if (K.nets[i].used && K.nets[i].kr_phase == KR_PHASE_2) need = 1;
			if (need) {
				int any = 0;
				for (int i = 0; i < K.nnet; i++) {
					if (!K.nets[i].used) continue;
					if (!queue_secure_beacon(i)) any = 1;
				}
				if (any) last_secure_beacon_ms = now;
			}
		}
	}
	if (tx_until && now < tx_until) {
		if (!mesh_adv_kick) return (int)(tx_until - now);
		if (now >= tx_kick) {
			hci_advertise_kick(h);
			tx_kick = now + mesh_adv_kick;
		}
		long long next = tx_kick < tx_until ? tx_kick : tx_until;
		return (int)(next - now);
	}
	if (tx_until) {	/* the head is done */
		hci_advertise_stop(h);
		tx_until = 0;
		tx_pop();
	}
	long long due = sar_maintenance(now);
	while (tx_count) {
		if (!hci_advertise(h, txq[tx_head].ad, txq[tx_head].len, mesh_adv_interval)) {
			tx_until = now + mesh_adv_ms;
			tx_kick = now + mesh_adv_kick;
			return mesh_adv_kick && mesh_adv_kick < mesh_adv_ms ? mesh_adv_kick : mesh_adv_ms;
		}
		fprintf(stderr, "blegw: advertising failed, message dropped\n");
		tx_pop();
	}
	return due < 0 ? -1 : (int)(due > now ? due - now : 0);
}
