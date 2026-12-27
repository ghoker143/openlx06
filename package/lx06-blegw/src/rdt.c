/* Mi reliable data transfer, see rdt.h. */
#include "rdt.h"
#include <string.h>

#define ACK_MS 3000		/* peer answer to a command or to the data */
#define FIRST_MS 5000		/* the peer starting a transfer we wait for */
#define GAP_MS 600		/* receiver: silence before asking for missing frames */
#define LOST_ROUNDS 4
#define MAX_LOST 8		/* SNs per lost list (fits a 20-byte write) */

static int ctl(struct rdt *r, uint8_t mode, uint8_t v)
{
	uint8_t f[4] = { 0, 0, mode, v };
	return r->send(r->ctx, f, 4);
}

static int fail(struct rdt *r)
{
	r->state = RDT_FAILED;
	return -1;
}

void rdt_recv(struct rdt *r, size_t cap, long long now)
{
	r->state = RDT_RECV_CMD;
	r->cap = cap > RDT_MAX ? RDT_MAX : cap;
	r->len = r->frames = r->received = 0;
	r->lost_rounds = 0;
	r->deadline = now + FIRST_MS;
}

static int send_frame(struct rdt *r, unsigned sn)
{
	uint8_t f[2 + RDT_CHUNK] = { (uint8_t)sn, (uint8_t)(sn >> 8) };
	size_t off = (size_t)(sn - 1) * RDT_CHUNK, k = r->len - off > RDT_CHUNK ? RDT_CHUNK : r->len - off;
	memcpy(f + 2, r->buf + off, k);
	return r->send(r->ctx, f, 2 + k);
}

int rdt_send(struct rdt *r, uint8_t type, const uint8_t *data, size_t len, long long now)
{
	if (!len || len > RDT_MAX) return fail(r);
	memcpy(r->buf, data, len);
	r->len = len;
	r->type = type;
	r->lost_rounds = 0;
	r->deadline = now + ACK_MS;
	if (len < RDT_CHUNK - 1) {
		uint8_t f[4 + RDT_CHUNK] = { 0, 0, 2, type };
		memcpy(f + 4, data, len);
		r->state = RDT_SEND_SINGLE;
		return r->send(r->ctx, f, 4 + len) ? fail(r) : 0;
	}
	r->frames = (unsigned)((len + RDT_CHUNK - 1) / RDT_CHUNK);
	uint8_t f[6] = { 0, 0, 0, type, (uint8_t)r->frames, (uint8_t)(r->frames >> 8) };
	r->state = RDT_SEND_READY;
	return r->send(r->ctx, f, 6) ? fail(r) : 0;
}

static int recv_complete(struct rdt *r)
{
	if (ctl(r, 1, 0)) return fail(r);
	r->state = RDT_OK;
	return 1;
}

static int ask_lost(struct rdt *r, long long now)
{
	if (++r->lost_rounds > LOST_ROUNDS) return fail(r);
	uint8_t f[4 + 2 * MAX_LOST] = { 0, 0, 1, 5 };
	size_t n = 4;
	for (unsigned sn = 1; sn <= r->frames && n < sizeof f; sn++)
		if (!r->got[sn - 1]) { f[n++] = (uint8_t)sn; f[n++] = (uint8_t)(sn >> 8); }
	r->last_rx = now;
	r->deadline = now + ACK_MS;
	return r->send(r->ctx, f, n) ? fail(r) : 0;
}

int rdt_input(struct rdt *r, const uint8_t *p, size_t n, long long now)
{
	if (n < 2) return 0;
	unsigned sn = p[0] | p[1] << 8;
	switch (r->state) {
	case RDT_RECV_CMD:
		if (sn || n < 4) return 0;
		if (p[2] == 2 && n > 4) {
			if (n - 4 > r->cap) return fail(r);
			r->type = p[3];
			memcpy(r->buf, p + 4, n - 4);
			r->len = n - 4;
			if (ctl(r, 3, 0)) return fail(r);
			r->state = RDT_OK;
			return 1;
		}
		if (p[2] == 0 && n == 6) {
			unsigned frames = p[4] | p[5] << 8;
			if (!frames || (size_t)(frames - 1) * RDT_CHUNK >= r->cap) {
				ctl(r, 1, 2);	/* busy: will not fit */
				return fail(r);
			}
			r->type = p[3];
			r->frames = frames;
			r->received = 0;
			r->len = 0;
			memset(r->got, 0, sizeof r->got);
			r->state = RDT_RECV_DATA;
			r->last_rx = now;
			r->deadline = now + ACK_MS;
			return ctl(r, 1, 1) ? fail(r) : 0;
		}
		return 0;
	case RDT_RECV_DATA: {
		if (!sn) {	/* the sender restarted */
			if (n == 6 && p[2] == 0) { r->state = RDT_RECV_CMD; return rdt_input(r, p, n, now); }
			return 0;
		}
		if (sn > r->frames) return 0;
		size_t k = n - 2, off = (size_t)(sn - 1) * RDT_CHUNK;
		if ((sn < r->frames && k != RDT_CHUNK) || (sn == r->frames && (!k || k > RDT_CHUNK)) || off + k > r->cap)
			return 0;
		memcpy(r->buf + off, p + 2, k);
		if (sn == r->frames) r->len = off + k;
		if (!r->got[sn - 1]) { r->got[sn - 1] = 1; r->received++; }
		r->last_rx = now;
		r->deadline = now + ACK_MS;
		if (r->received == r->frames) return recv_complete(r);
		/* the last frame arrived but some are missing: ask right away */
		if (sn == r->frames) return ask_lost(r, now);
		return 0;
	}
	case RDT_SEND_SINGLE:
		if (sn || n < 4 || p[2] != 3) return 0;
		if (p[3]) return fail(r);
		r->state = RDT_OK;
		return 1;
	case RDT_SEND_READY:
	case RDT_SEND_DONE:
		if (sn || n < 4 || p[2] != 1) return 0;
		if (p[3] == 1 && r->state == RDT_SEND_READY) {
			for (unsigned i = 1; i <= r->frames; i++)
				if (send_frame(r, i)) return fail(r);
			r->state = RDT_SEND_DONE;
			r->deadline = now + ACK_MS;
			return 0;
		}
		if (p[3] == 0 && r->state == RDT_SEND_DONE) { r->state = RDT_OK; return 1; }
		if (p[3] == 5 && r->state == RDT_SEND_DONE) {
			if (++r->lost_rounds > LOST_ROUNDS) return fail(r);
			for (size_t i = 4; i + 1 < n; i += 2) {
				unsigned lost = p[i] | p[i + 1] << 8;
				if (lost >= 1 && lost <= r->frames && send_frame(r, lost)) return fail(r);
			}
			r->deadline = now + ACK_MS;
			return 0;
		}
		if (p[3] == 1) return 0;	/* a repeated "ready" */
		return fail(r);
	}
	return 0;
}

int rdt_tick(struct rdt *r, long long now)
{
	switch (r->state) {
	case RDT_RECV_DATA:
		if (now - r->last_rx >= GAP_MS && r->received < r->frames) {
			if (ask_lost(r, now)) return -1;
			return GAP_MS;
		}
		if (now >= r->deadline) return fail(r);
		return (int)(r->last_rx + GAP_MS - now);
	case RDT_RECV_CMD:
	case RDT_SEND_SINGLE:
	case RDT_SEND_READY:
	case RDT_SEND_DONE:
		if (now >= r->deadline) return fail(r);
		return (int)(r->deadline - now);
	case RDT_FAILED:
		return -1;
	}
	return 60000;
}
