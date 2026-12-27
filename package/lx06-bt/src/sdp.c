/* Minimal SDP server: ServiceSearch, ServiceAttribute and ServiceSearchAttribute with continuation.
 * Records are pre-encoded data elements; a UUID pattern matches every UUID that appears in a record
 * (service classes, protocols, profiles, browse group), as the specification requires. */
#include "sdp.h"
#include <string.h>

#define PDU_ERROR 0x01
#define PDU_SEARCH_REQ 0x02
#define PDU_SEARCH_RSP 0x03
#define PDU_ATTR_REQ 0x04
#define PDU_ATTR_RSP 0x05
#define PDU_SEARCH_ATTR_REQ 0x06
#define PDU_SEARCH_ATTR_RSP 0x07

#define ERR_BAD_HANDLE 0x0002
#define ERR_SYNTAX 0x0003
#define ERR_PDU_SIZE 0x0004
#define ERR_CONTINUATION 0x0005

#define MAX_ATTRS 12
#define MAX_RECORDS 4
#define MAX_UUIDS 12

struct attr { uint16_t id; uint8_t len; uint8_t val[48]; };
struct record {
	uint32_t handle;
	int nattr;
	struct attr a[MAX_ATTRS];
	int nuuid;
	uint32_t uuid[MAX_UUIDS];	/* 16/32-bit short forms of the Bluetooth base UUID */
};

static struct record recs[MAX_RECORDS];
static int nrec;

/* ---------- data element builders ---------- */

struct de { uint8_t *p; size_t n; };

static void u8(struct de *d, uint8_t v) { d->p[d->n++] = v; }
static void be16(struct de *d, uint16_t v) { u8(d, (uint8_t)(v >> 8)); u8(d, (uint8_t)v); }
static void be32(struct de *d, uint32_t v) { be16(d, (uint16_t)(v >> 16)); be16(d, (uint16_t)v); }
static void de_uint16(struct de *d, uint16_t v) { u8(d, 0x09); be16(d, v); }
static void de_uint32(struct de *d, uint32_t v) { u8(d, 0x0a); be32(d, v); }
static void de_uuid16(struct de *d, uint16_t v) { u8(d, 0x19); be16(d, v); }
/* sequence with 8-bit length: returns the offset of the length byte to patch */
static size_t seq_open(struct de *d) { u8(d, 0x35); u8(d, 0); return d->n - 1; }
static void seq_close(struct de *d, size_t at) { d->p[at] = (uint8_t)(d->n - at - 1); }

static struct record *rec_new(uint32_t handle)
{
	struct record *r = &recs[nrec++];
	memset(r, 0, sizeof *r);
	r->handle = handle;
	return r;
}

static struct de attr_open(struct record *r, uint16_t id)
{
	struct attr *a = &r->a[r->nattr++];
	a->id = id;
	return (struct de){ a->val, 0 };
}

static void attr_close(struct record *r, struct de *d) { r->a[r->nattr - 1].len = (uint8_t)d->n; }

static void uuid_add(struct record *r, uint32_t u)
{
	for (int i = 0; i < r->nuuid; i++)
		if (r->uuid[i] == u) return;
	if (r->nuuid < MAX_UUIDS) r->uuid[r->nuuid++] = u;
}

static void common(struct record *r, const uint16_t *classes, int nclass, uint16_t psm, uint16_t proto,
		   uint16_t proto_ver, uint16_t profile, uint16_t profile_ver, uint16_t features, const char *name)
{
	struct de d = attr_open(r, 0x0000);
	de_uint32(&d, r->handle);
	attr_close(r, &d);

	d = attr_open(r, 0x0001);	/* ServiceClassIDList */
	size_t s = seq_open(&d);
	for (int i = 0; i < nclass; i++) { de_uuid16(&d, classes[i]); uuid_add(r, classes[i]); }
	seq_close(&d, s);
	attr_close(r, &d);

	d = attr_open(r, 0x0004);	/* ProtocolDescriptorList: L2CAP(psm), proto(version) */
	s = seq_open(&d);
	size_t l2 = seq_open(&d);
	de_uuid16(&d, 0x0100);
	de_uint16(&d, psm);
	seq_close(&d, l2);
	size_t pr = seq_open(&d);
	de_uuid16(&d, proto);
	de_uint16(&d, proto_ver);
	seq_close(&d, pr);
	seq_close(&d, s);
	attr_close(r, &d);
	uuid_add(r, 0x0100);
	uuid_add(r, proto);

	d = attr_open(r, 0x0005);	/* BrowseGroupList: PublicBrowseRoot */
	s = seq_open(&d);
	de_uuid16(&d, 0x1002);
	seq_close(&d, s);
	attr_close(r, &d);
	uuid_add(r, 0x1002);

	d = attr_open(r, 0x0006);	/* LanguageBaseAttributeIDList: "en", UTF-8, base 0x0100 */
	s = seq_open(&d);
	de_uint16(&d, 0x656e);
	de_uint16(&d, 0x006a);
	de_uint16(&d, 0x0100);
	seq_close(&d, s);
	attr_close(r, &d);

	d = attr_open(r, 0x0009);	/* BluetoothProfileDescriptorList */
	s = seq_open(&d);
	size_t p = seq_open(&d);
	de_uuid16(&d, profile);
	de_uint16(&d, profile_ver);
	seq_close(&d, p);
	seq_close(&d, s);
	attr_close(r, &d);
	uuid_add(r, profile);

	d = attr_open(r, 0x0100);	/* ServiceName */
	size_t nl = strlen(name);
	u8(&d, 0x25);
	u8(&d, (uint8_t)nl);
	memcpy(d.p + d.n, name, nl);
	d.n += nl;
	attr_close(r, &d);

	d = attr_open(r, 0x0311);	/* SupportedFeatures */
	de_uint16(&d, features);
	attr_close(r, &d);
}

void sdp_init(unsigned records)
{
	nrec = 0;
	if (records & SDP_REC_A2DP_SINK) {
		static const uint16_t c[] = { 0x110B };	/* AudioSink */
		/* AVDTP 1.3, A2DP 1.3, features: speaker */
		common(rec_new(0x00010001), c, 1, 0x0019, 0x0019, 0x0103, 0x110D, 0x0103, 0x0002, "Audio Sink");
	}
	/* AVCTP 1.4, AVRCP 1.6; TG category 2 (monitor/amplifier: volume), CT category 1 (player) */
	if (records & SDP_REC_AVRCP) {
		static const uint16_t tg[] = { 0x110C };		/* A/V_RemoteControlTarget */
		common(rec_new(0x00010002), tg, 1, 0x0017, 0x0017, 0x0104, 0x110E, 0x0106, 0x0002, "AVRCP Target");
	}
	if (records & (SDP_REC_AVRCP | SDP_REC_AVRCP_CT)) {
		static const uint16_t ct[] = { 0x110E, 0x110F };	/* A/V_RemoteControl, ...Controller */
		common(rec_new(0x00010003), ct, 2, 0x0017, 0x0017, 0x0104, 0x110E, 0x0106, 0x0001, "AVRCP Controller");
	}
}

/* ---------- request parsing ---------- */

struct rd { const uint8_t *p; size_t n, i; int bad; };

static uint8_t g8(struct rd *r) { if (r->i + 1 > r->n) { r->bad = 1; return 0; } return r->p[r->i++]; }
static uint16_t g16(struct rd *r) { uint16_t v = (uint16_t)(g8(r) << 8); return v | g8(r); }
static uint32_t g32(struct rd *r) { uint32_t v = (uint32_t)g16(r) << 16; return v | g16(r); }

/* a data element sequence header: returns its payload length, or -1 */
static long seq_len(struct rd *r)
{
	uint8_t h = g8(r);
	if ((h >> 3) != 6) { r->bad = 1; return -1; }
	long len;
	switch (h & 7) {
	case 5: len = g8(r); break;
	case 6: len = g16(r); break;
	case 7: len = (long)g32(r); break;
	default: r->bad = 1; return -1;
	}
	if (r->bad || (size_t)len > r->n - r->i) { r->bad = 1; return -1; }
	return len;
}

static const uint8_t base_uuid[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb };

/* UUID element -> 32-bit short form; 128-bit UUIDs outside the base never match (returns 0, ok) */
static int read_uuid(struct rd *r, uint32_t *out, int *valid)
{
	uint8_t h = g8(r);
	*valid = 1;
	if (h == 0x19) *out = g16(r);
	else if (h == 0x1a) *out = g32(r);
	else if (h == 0x1c) {
		if (r->i + 16 > r->n) { r->bad = 1; return -1; }
		*out = (uint32_t)r->p[r->i] << 24 | (uint32_t)r->p[r->i + 1] << 16 | (uint32_t)r->p[r->i + 2] << 8 | r->p[r->i + 3];
		*valid = !memcmp(r->p + r->i + 4, base_uuid, 12);
		r->i += 16;
	} else { r->bad = 1; return -1; }
	return r->bad ? -1 : 0;
}

/* ServiceSearchPattern: 1..12 UUIDs; a record matches when it contains all of them */
static int read_pattern(struct rd *r, uint32_t *u, int *valid, int *n)
{
	long len = seq_len(r);
	if (len <= 0) return -1;
	size_t end = r->i + (size_t)len;
	*n = 0;
	while (r->i < end) {
		if (*n >= 12 || read_uuid(r, &u[*n], &valid[*n])) return -1;
		(*n)++;
	}
	return r->i == end && *n ? 0 : -1;
}

static int matches(const struct record *rec, const uint32_t *u, const int *valid, int n)
{
	for (int i = 0; i < n; i++) {
		if (!valid[i]) return 0;
		int found = 0;
		for (int k = 0; k < rec->nuuid && !found; k++) found = rec->uuid[k] == u[i];
		if (!found) return 0;
	}
	return 1;
}

/* AttributeIDList: uint16 ids and uint32 ranges (hi = first, lo = last) */
struct ranges { int n; uint16_t lo[16], hi[16]; };

static int read_ranges(struct rd *r, struct ranges *g)
{
	long len = seq_len(r);
	if (len <= 0) return -1;
	size_t end = r->i + (size_t)len;
	g->n = 0;
	while (r->i < end) {
		if (g->n >= 16) return -1;
		uint8_t h = g8(r);
		if (h == 0x09) { g->lo[g->n] = g->hi[g->n] = g16(r); }
		else if (h == 0x0a) { g->lo[g->n] = g16(r); g->hi[g->n] = g16(r); }
		else return -1;
		if (r->bad || g->lo[g->n] > g->hi[g->n]) return -1;
		g->n++;
	}
	return r->i == end ? 0 : -1;
}

static int in_ranges(const struct ranges *g, uint16_t id)
{
	for (int i = 0; i < g->n; i++)
		if (id >= g->lo[i] && id <= g->hi[i]) return 1;
	return 0;
}

/* one record's requested attributes as a data element sequence (16-bit length) */
static size_t attr_list(const struct record *rec, const struct ranges *g, uint8_t *out)
{
	struct de d = { out, 0 };
	u8(&d, 0x36);
	be16(&d, 0);
	for (int i = 0; i < rec->nattr; i++) {
		if (!in_ranges(g, rec->a[i].id)) continue;
		de_uint16(&d, rec->a[i].id);
		memcpy(d.p + d.n, rec->a[i].val, rec->a[i].len);
		d.n += rec->a[i].len;
	}
	out[1] = (uint8_t)((d.n - 3) >> 8);
	out[2] = (uint8_t)(d.n - 3);
	return d.n;
}

static size_t error_rsp(uint8_t *rsp, uint16_t tid, uint16_t code)
{
	rsp[0] = PDU_ERROR;
	rsp[1] = (uint8_t)(tid >> 8); rsp[2] = (uint8_t)tid;
	rsp[3] = 0; rsp[4] = 2;
	rsp[5] = (uint8_t)(code >> 8); rsp[6] = (uint8_t)code;
	return 7;
}

/* Continuation: our state is 2 bytes, the offset already sent of the full attribute response. */
static int read_cont(struct rd *r, size_t total, size_t *off)
{
	uint8_t n = g8(r);
	if (r->bad) return -1;
	if (n == 0) { *off = 0; return 0; }
	if (n != 2) return -1;
	*off = g16(r);
	return r->bad || *off >= total ? -1 : 0;
}

size_t sdp_handle(const uint8_t *req, size_t n, uint8_t *rsp, size_t cap, uint16_t mtu)
{
	if (n < 5 || cap < 48) return 0;
	uint8_t pdu = req[0];
	uint16_t tid = (uint16_t)(req[1] << 8 | req[2]), plen = (uint16_t)(req[3] << 8 | req[4]);
	if ((size_t)plen != n - 5) return error_rsp(rsp, tid, ERR_PDU_SIZE);
	if (mtu < 48) mtu = 48;
	if (cap > mtu) cap = mtu;
	struct rd r = { req + 5, plen, 0, 0 };
	uint32_t u[12];
	int valid[12], nu;

	if (pdu == PDU_SEARCH_REQ) {
		if (read_pattern(&r, u, valid, &nu)) return error_rsp(rsp, tid, ERR_SYNTAX);
		uint16_t max = g16(&r);
		size_t off = 0;
		uint32_t found[MAX_RECORDS];
		size_t nf = 0;
		for (int i = 0; i < nrec; i++)
			if (matches(&recs[i], u, valid, nu)) found[nf++] = recs[i].handle;
		if (nf > max) nf = max;
		if (r.bad || read_cont(&r, 1, &off) || off) return error_rsp(rsp, tid, ERR_CONTINUATION);
		/* at most 4 records: always fits in one response */
		rsp[0] = PDU_SEARCH_RSP;
		rsp[1] = (uint8_t)(tid >> 8); rsp[2] = (uint8_t)tid;
		size_t k = 5;
		rsp[k++] = 0; rsp[k++] = (uint8_t)nf;	/* total */
		rsp[k++] = 0; rsp[k++] = (uint8_t)nf;	/* current */
		for (size_t i = 0; i < nf; i++) {
			rsp[k++] = (uint8_t)(found[i] >> 24); rsp[k++] = (uint8_t)(found[i] >> 16);
			rsp[k++] = (uint8_t)(found[i] >> 8); rsp[k++] = (uint8_t)found[i];
		}
		rsp[k++] = 0;	/* no continuation */
		rsp[3] = (uint8_t)((k - 5) >> 8); rsp[4] = (uint8_t)(k - 5);
		return k;
	}

	uint8_t full[1024];
	size_t total = 0;
	struct ranges g;
	uint16_t max;
	if (pdu == PDU_ATTR_REQ) {
		uint32_t h = g32(&r);
		max = g16(&r);
		if (r.bad || read_ranges(&r, &g)) return error_rsp(rsp, tid, ERR_SYNTAX);
		const struct record *rec = NULL;
		for (int i = 0; i < nrec; i++)
			if (recs[i].handle == h) rec = &recs[i];
		if (!rec) return error_rsp(rsp, tid, ERR_BAD_HANDLE);
		total = attr_list(rec, &g, full);
	} else if (pdu == PDU_SEARCH_ATTR_REQ) {
		if (read_pattern(&r, u, valid, &nu)) return error_rsp(rsp, tid, ERR_SYNTAX);
		max = g16(&r);
		if (r.bad || read_ranges(&r, &g)) return error_rsp(rsp, tid, ERR_SYNTAX);
		total = 3;
		for (int i = 0; i < nrec; i++)
			if (matches(&recs[i], u, valid, nu)) total += attr_list(&recs[i], &g, full + total);
		full[0] = 0x36;
		full[1] = (uint8_t)((total - 3) >> 8);
		full[2] = (uint8_t)(total - 3);
	} else
		return error_rsp(rsp, tid, ERR_SYNTAX);

	size_t off = 0;
	if (max < 7) return error_rsp(rsp, tid, ERR_SYNTAX);
	if (read_cont(&r, total, &off)) return error_rsp(rsp, tid, ERR_CONTINUATION);
	/* header 5 + byte count 2 + continuation (1 + 2) */
	size_t room = cap - 5 - 2 - 3;
	if (room > max) room = max;
	size_t chunk = total - off < room ? total - off : room;
	rsp[0] = pdu == PDU_ATTR_REQ ? PDU_ATTR_RSP : PDU_SEARCH_ATTR_RSP;
	rsp[1] = (uint8_t)(tid >> 8); rsp[2] = (uint8_t)tid;
	size_t k = 5;
	rsp[k++] = (uint8_t)(chunk >> 8); rsp[k++] = (uint8_t)chunk;
	memcpy(rsp + k, full + off, chunk);
	k += chunk;
	if (off + chunk < total) {
		rsp[k++] = 2;
		rsp[k++] = (uint8_t)((off + chunk) >> 8);
		rsp[k++] = (uint8_t)(off + chunk);
	} else
		rsp[k++] = 0;
	rsp[3] = (uint8_t)((k - 5) >> 8); rsp[4] = (uint8_t)(k - 5);
	return k;
}
