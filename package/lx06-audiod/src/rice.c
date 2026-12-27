/* Wake-word engine compatible with the stock "Rice" models. See rice.h.
 *
 * Model container (vendor/wakeup/kws-l?.bin) is a tagged binary format:
 *   e2 <len> <n> {<klen> key value}*   map    (len counts from the type byte; 1 byte, or 4 BE bytes with bit 31 set)
 *   e0 <len> <n> {value}*              list
 *   c0 <len32 BE> payload              blob (payload may itself be a map/list)
 *   a0 <n> bytes 00                    string
 *   20/21 u8/s8, 40/41 u16/s16 BE, 80/81 u32/s32 BE, 62 f32 BE, 63 f64 BE
 * Top level: { list: [ {conf}, {model: Kaldi TransitionModel}, {fst: OpenFst VectorFst}, {am: Soil TDNN}, {prior} ] }
 */
#include "dsp.h"
#include "rice.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DIM 1024
#define MAX_COMP 48
#define MAX_PDF 64
#define CACHE 128		/* frames kept of the outputs that are spliced */
#define FEAT_RING 190		/* stock keeps 190 feature frames for the L2 re-decode */
#define CONFIRM_FRAMES 60	/* L2 must confirm within 60 frames of the L1 hit (stock xaudio: 0x364) */
#define PRE_FRAMES 30		/* L2 starts 30 frames before the L1 keyword start (stock: 0x300) */
#define FEAT_DELAY 12		/* package index of a frame's end = feature row + 12 (2 MFCC + 9 right ctx + 1) */

/* ---------------------------------------------------------------- container */

struct blob { const uint8_t *p; size_t n; };

struct tlv_ctx {
	struct blob model, fst, am;
	char version[64], kwseq[32];
	int min_self, max_self, left_ctx, right_ctx, nprior;
	float prior[MAX_PDF];
	int ok;
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static size_t tlv_len(const uint8_t *p, size_t *hdr)
{
	if (p[0] & 0x80) { *hdr = 4; return be32(p) & 0x7fffffff; }
	*hdr = 1;
	return p[0];
}

static int tlv_value(const uint8_t *p, const uint8_t *end, const char *key, struct tlv_ctx *c, size_t *used);

static int tlv_set_number(const char *key, double v, struct tlv_ctx *c)
{
	if (!strcmp(key, "--min-self-loop-frame")) c->min_self = (int)v;
	else if (!strcmp(key, "--max-self-loop-frame")) c->max_self = (int)v;
	else if (!strcmp(key, "left_context")) c->left_ctx = (int)v;
	else if (!strcmp(key, "right_context")) c->right_ctx = (int)v;
	else if (!strcmp(key, "log_priors")) {
		if (c->nprior >= MAX_PDF) return -1;
		c->prior[c->nprior++] = (float)v;
	}
	return 0;
}

static int tlv_container(const uint8_t *p, const uint8_t *end, const char *key, struct tlv_ctx *c, size_t *used)
{
	size_t h, len = tlv_len(p + 1, &h);
	const uint8_t *q = p + 1 + h, *e = p + len;
	int map = p[0] == 0xe2, n;

	if (e > end || q >= e) return -1;
	n = *q++;
	for (int i = 0; i < n; i++) {
		char k[64];
		size_t u;
		const char *sub = key;
		if (map) {
			int kl = *q++;
			if (kl >= (int)sizeof k || q + kl > e) return -1;
			memcpy(k, q, kl); k[kl] = 0; q += kl;
			sub = k;
		}
		if (tlv_value(q, e, sub, c, &u)) return -1;
		q += u;
	}
	if (q != e) return -1;
	*used = len;
	return 0;
}

static int tlv_value(const uint8_t *p, const uint8_t *end, const char *key, struct tlv_ctx *c, size_t *used)
{
	union { uint32_t u; float f; } f32;
	union { uint64_t u; double d; } f64;

	if (p >= end) return -1;
	switch (p[0]) {
	case 0xe2: case 0xe0:
		return tlv_container(p, end, key, c, used);
	case 0xc0: {
		size_t n = be32(p + 1), u;
		const uint8_t *q = p + 5;
		if (q + n > end) return -1;
		*used = 5 + n;
		if (n && (q[0] == 0xe2 || q[0] == 0xe0))
			return tlv_container(q, q + n, key, c, &u);
		if (!strcmp(key, "model")) c->model = (struct blob){ q, n };
		else if (!strcmp(key, "fst")) c->fst = (struct blob){ q, n };
		else if (!strcmp(key, "am")) c->am = (struct blob){ q, n };
		return 0;
	}
	case 0xa0: {
		int n = p[1];
		char *dst = !strcmp(key, "--model-version") ? c->version : !strcmp(key, "--keyword-seq") ? c->kwseq : NULL;
		if (p + 3 + n > end) return -1;
		if (dst && n < 32) { memcpy(dst, p + 2, n); dst[n] = 0; }
		*used = 3 + n;
		return 0;
	}
	case 0x20: *used = 2; return tlv_set_number(key, p[1], c);
	case 0x21: *used = 2; return tlv_set_number(key, (int8_t)p[1], c);
	case 0x40: *used = 3; return tlv_set_number(key, p[1] << 8 | p[2], c);
	case 0x41: *used = 3; return tlv_set_number(key, (int16_t)(p[1] << 8 | p[2]), c);
	case 0x80: *used = 5; return tlv_set_number(key, be32(p + 1), c);
	case 0x81: *used = 5; return tlv_set_number(key, (int32_t)be32(p + 1), c);
	case 0x62: f32.u = be32(p + 1); *used = 5; return tlv_set_number(key, f32.f, c);
	case 0x63: f64.u = (uint64_t)be32(p + 1) << 32 | be32(p + 5); *used = 9; return tlv_set_number(key, f64.d, c);
	}
	fprintf(stderr, "rice: unknown tag %#x for %s\n", p[0], key);
	return -1;
}

/* ---------------------------------------------------------------- Kaldi TransitionModel (binary) */

struct rd { const uint8_t *p, *e; int err; };

static void rd_ws(struct rd *r) { while (r->p < r->e && (*r->p == ' ' || *r->p == '\n')) r->p++; }

static int rd_token(struct rd *r, const char *t)
{
	size_t n = strlen(t);
	rd_ws(r);
	if ((size_t)(r->e - r->p) < n || memcmp(r->p, t, n)) { r->err = 1; return 0; }
	r->p += n;
	return 1;
}

static int32_t rd_raw32(struct rd *r)
{
	int32_t v = 0;
	if (r->e - r->p < 4) { r->err = 1; return 0; }
	memcpy(&v, r->p, 4); r->p += 4;
	return v;
}

static int32_t rd_int(struct rd *r)	/* Kaldi binary basic type: size byte (4) + value */
{
	rd_ws(r);
	if (r->p >= r->e || *r->p != 4) { r->err = 1; return 0; }
	r->p++;
	return rd_raw32(r);
}

static int load_tm(struct blob b, int **id2pdf, int *ntid)
{
	struct rd r = { b.p, b.p + b.n, 0 };
	int nphone, nentry, *phone2idx = NULL, *ntrans_state = NULL, nent_states[16] = { 0 };
	int *trans_dst[16] = { 0 }, ret = -1, cap = 0, n = 1, *map = NULL;

	if (b.n < 2 || memcmp(b.p, "\0B", 2)) return -1;
	r.p += 2;
	rd_token(&r, "<TransitionModel>"); rd_token(&r, "<Topology>");
	nphone = rd_int(&r); r.p += 4 * (nphone > 0 ? nphone : 0);		/* phone list */
	{
		int k = rd_int(&r);
		if (k <= 0 || k > 4096) goto out;
		phone2idx = calloc(k, sizeof *phone2idx);
		for (int i = 0; i < k; i++) phone2idx[i] = rd_raw32(&r);
	}
	nentry = rd_int(&r);
	if (r.err || nentry <= 0 || nentry > 16) goto out;
	ntrans_state = calloc(16 * 8, sizeof *ntrans_state);
	for (int e = 0; e < nentry; e++) {
		int m = rd_int(&r);
		if (m <= 0 || m > 8) goto out;
		nent_states[e] = m;
		trans_dst[e] = calloc(8 * 8, sizeof(int));
		for (int s = 0; s < m; s++) {
			int k;
			rd_int(&r);				/* pdf class */
			k = rd_int(&r);
			if (k < 0 || k > 8) goto out;
			ntrans_state[e * 8 + s] = k;
			for (int t = 0; t < k; t++) {
				trans_dst[e][s * 8 + t] = rd_int(&r);
				rd_int(&r);			/* probability (float, same encoding) */
			}
		}
	}
	rd_token(&r, "</Topology>");
	rd_ws(&r);
	{
		int tuples = r.e - r.p > 8 && !memcmp(r.p, "<Tuples>", 8);
		int nt;
		if (!rd_token(&r, tuples ? "<Tuples>" : "<Triples>")) goto out;
		nt = rd_int(&r);
		if (r.err || nt <= 0 || nt > 4096) goto out;
		for (int i = 0; i < nt; i++) {
			int phone = rd_int(&r), hs = rd_int(&r), fpdf = rd_int(&r), spdf = tuples ? rd_int(&r) : fpdf;
			int e = phone2idx[phone];
			if (r.err || e < 0 || e >= nentry || hs >= nent_states[e]) goto out;
			for (int t = 0; t < ntrans_state[e * 8 + hs]; t++) {
				if (n >= cap) { cap = cap ? 2 * cap : 64; map = realloc(map, cap * sizeof *map); }
				map[n++] = trans_dst[e][hs * 8 + t] == hs ? spdf : fpdf;
			}
		}
	}
	if (r.err) goto out;
	map[0] = -1;
	*id2pdf = map; *ntid = n; map = NULL;
	ret = 0;
out:
	for (int e = 0; e < 16; e++) free(trans_dst[e]);
	free(phone2idx); free(ntrans_state); free(map);
	return ret;
}

/* ---------------------------------------------------------------- OpenFst VectorFst (binary, standard arcs) */

struct arc { int32_t ilabel, olabel; float weight; int32_t next; };
struct fst { int nstates, start; int *first; struct arc *arcs; };	/* arcs of s: [first[s], first[s+1]) */

static int load_fst(struct blob b, struct fst *f)
{
	const uint8_t *p = b.p, *e = b.p + b.n;
	int64_t start, nstates, narcs;
	uint32_t magic;
	int32_t n;

	memcpy(&magic, p, 4); p += 4;
	if (magic != 0x7eb2fdd6) return -1;
	for (int i = 0; i < 2; i++) { memcpy(&n, p, 4); p += 4 + n; }	/* "vector", "standard" */
	p += 4 + 4 + 8;							/* version, flags, properties */
	memcpy(&start, p, 8); memcpy(&nstates, p + 8, 8); p += 24;	/* header arc count is 0 (unset) here */
	narcs = (e - p) / 16;						/* upper bound */
	if (nstates <= 0 || nstates > 4096 || start < 0 || start >= nstates) return -1;
	f->nstates = (int)nstates; f->start = (int)start;
	f->first = calloc(nstates + 1, sizeof *f->first);
	f->arcs = calloc(narcs ? narcs : 1, sizeof *f->arcs);
	for (int s = 0, a = 0; s < nstates; s++) {
		int64_t k;
		if (e - p < 12) return -1;
		memcpy(&k, p + 4, 8); p += 12;				/* final weight, arc count */
		f->first[s] = a;
		if (k < 0 || a + k > narcs || e - p < 16 * k) return -1;
		memcpy(f->arcs + a, p, 16 * k); p += 16 * k; a += (int)k;
		f->first[s + 1] = a;
	}
	return p == e ? 0 : -1;
}

/* ---------------------------------------------------------------- Soil TDNN (Xiaomi inference engine, binary model) */

enum { C_INPUT = 1, C_SPLICE = 6, C_PAD = 7, C_AFFINE = 8, C_RELU = 9, C_NORM = 17, C_LOGSOFTMAX = 19 };

struct comp {
	int type, in, dim;		/* input component, output dim */
	int noff, off[8];		/* splice */
	struct affine affine;
	float rms;			/* normalize target */
	int slots;			/* frames kept: CACHE if spliced, or only the last one */
	float *cache;			/* slots x dim */
	int64_t *tag;			/* their numbers */
};

struct net { int ncomp; struct comp c[MAX_COMP]; int left, right; };

static int load_net(struct blob b, struct net *nt)
{
	const int32_t *p = (const int32_t *)b.p, *e = (const int32_t *)(b.p + (b.n & ~3u));
#define NEXT() (p < e ? *p++ : (bad = 1, 0))
	int bad = 0, n = NEXT();

	if (n <= 0 || n > MAX_COMP) return -1;
	nt->ncomp = n;
	for (int i = 0; i < n && !bad; i++) {
		struct comp *c = &nt->c[i];
		c->type = NEXT();
		switch (c->type) {
		case C_INPUT: c->dim = 40; break;
		case C_PAD: NEXT(); NEXT(); NEXT(); NEXT(); break;	/* left, right, replicate, flag */
		case C_SPLICE: {
			int in = NEXT(), out = NEXT();
			for (int k = 0; k < 5; k++) NEXT();		/* subsampling, skip flags */
			if (NEXT()) {
				c->noff = NEXT();
				if (c->noff <= 0 || c->noff > 8) return -1;
				NEXT();					/* span */
				for (int k = 0; k < c->noff; k++) c->off[k] = NEXT();
			}
			c->dim = out;
			if (out != in * c->noff) return -1;
			break;
		}
		case C_AFFINE: {
			int in = NEXT(), out = NEXT();
			if (in <= 0 || out <= 0 || in > MAX_DIM || out > MAX_DIM || e - p < (long)in * out + out) return -1;
			if (affine_init(&c->affine, p, p + in * out, in, out)) return -1;
			p += in * out + out;
			c->dim = out;
			break;
		}
		case C_RELU: case C_LOGSOFTMAX:
			if (c->type == C_LOGSOFTMAX) { NEXT(); NEXT(); }
			break;
		case C_NORM: {
			int dim = NEXT();
			NEXT(); NEXT(); NEXT();				/* divide, minus, reverse */
			memcpy(&c->rms, p, 4); NEXT();
			if (NEXT() != 0) return -1;			/* external mean/var vectors: unused by these models */
			c->dim = dim;
			break;
		}
		default:
			fprintf(stderr, "rice: unsupported Soil component type %d\n", c->type);
			return -1;
		}
		if (c->type != C_INPUT) {
			int k = NEXT();
			if (k != 1) return -1;
			c->in = NEXT();
			if (c->in < 0 || c->in >= i) return -1;
			if (!c->dim) c->dim = nt->c[c->in].dim;
			if (c->type == C_AFFINE && c->affine.in != nt->c[c->in].dim) return -1;
		}
	}
	if (bad || p != e) return -1;
#undef NEXT
	for (int i = 0; i < n; i++) nt->c[i].slots = 1;
	for (int i = 0; i < n; i++) {
		int in = nt->c[i].in;
		if (nt->c[i].type != C_SPLICE) continue;
		while (nt->c[in].type == C_PAD) in = nt->c[in].in;
		nt->c[in].slots = CACHE;
	}
	for (int i = 0; i < n; i++) {
		struct comp *c = &nt->c[i];
		if (c->type == C_INPUT || c->type == C_PAD) c->slots = 0;	/* have no output of their own */
		c->cache = calloc((size_t)c->slots * c->dim, sizeof(float));
		c->tag = calloc(c->slots, sizeof *c->tag);
		if (c->slots && (!c->cache || !c->tag)) return -1;
	}
	return 0;
}

static void net_reset(struct net *nt)
{
	for (int i = 0; i < nt->ncomp; i++)
		for (int k = 0; k < nt->c[i].slots; k++) nt->c[i].tag[k] = INT64_MIN;
}

/* Output of component i at segment frame t. Frames before 0 replicate frame 0 (Soil padding);
 * the caller only asks for frames whose right context is already available. */
static const float *net_get(struct net *nt, int i, int64_t t, const float *(*feat)(void *, int64_t), void *fa)
{
	struct comp *c = &nt->c[i];
	float *y;
	int slot;

	if (c->type == C_INPUT) return feat(fa, t < 0 ? 0 : t);
	if (c->type == C_PAD) return net_get(nt, c->in, t < 0 ? 0 : t, feat, fa);
	slot = (int)(((t % c->slots) + c->slots) % c->slots);
	y = c->cache + (size_t)slot * c->dim;
	if (c->tag[slot] == t) return y;
	switch (c->type) {
	case C_SPLICE: {
		int d = nt->c[c->in].dim;
		for (int k = 0; k < c->noff; k++)
			memcpy(y + k * d, net_get(nt, c->in, t + c->off[k], feat, fa), d * sizeof(float));
		break;
	}
	case C_AFFINE: {
		affine_run(&c->affine, net_get(nt, c->in, t, feat, fa), y);
		break;
	}
	case C_RELU: {
		const float *x = net_get(nt, c->in, t, feat, fa);
		for (int k = 0; k < c->dim; k++) y[k] = x[k] > 0 ? x[k] : 0;
		break;
	}
	case C_NORM: {
		const float *x = net_get(nt, c->in, t, feat, fa);
		float ss = dot(x, x, c->dim) / c->dim, scale = ss > 0 ? c->rms / sqrtf(ss) : 0;
		for (int k = 0; k < c->dim; k++) y[k] = x[k] * scale;
		break;
	}
	case C_LOGSOFTMAX: {
		const float *x = net_get(nt, c->in, t, feat, fa);
		float m = x[0];
		double s = 0;
		for (int k = 1; k < c->dim; k++) if (x[k] > m) m = x[k];
		for (int k = 0; k < c->dim; k++) s += exp(x[k] - m);
		for (int k = 0; k < c->dim; k++) y[k] = x[k] - m - (float)log(s);
		break;
	}
	}
	c->tag[slot] = t;
	return y;
}

/* ---------------------------------------------------------------- MFCC (Kaldi defaults: 25/10 ms, povey, preemph 0.97) */

#define FL 400
#define NFFT 512
#define NMEL 40
#define NCEP 40

struct mfcc {
	float win[FL], mel[NMEL][NFFT / 2], dct[NCEP][NMEL], lifter[NCEP];
	int melb[NMEL][2];		/* first/last nonzero bin */
	struct rfft fft;
	int16_t hist[FL + RICE_FRAME_SAMPLES];
	int nhist;
};

static double mel_scale(double f) { return 1127.0 * log(1.0 + f / 700.0); }

static void mfcc_init(struct mfcc *m, float lo, float hi)
{
	double mlo, mhi, d;

	for (int i = 0; i < FL; i++) m->win[i] = (float)pow(0.5 - 0.5 * cos(2 * M_PI * i / (FL - 1)), 0.85);
	if (hi <= 0) hi += 8000;
	mlo = mel_scale(lo); mhi = mel_scale(hi); d = (mhi - mlo) / (NMEL + 1);
	for (int b = 0; b < NMEL; b++) {
		double l = mlo + b * d, c = l + d, r = c + d;
		m->melb[b][0] = NFFT / 2; m->melb[b][1] = -1;
		for (int i = 0; i < NFFT / 2; i++) {
			double f = mel_scale(16000.0 / NFFT * i), w = 0;
			if (f > l && f < r) w = f <= c ? (f - l) / (c - l) : (r - f) / (r - c);
			m->mel[b][i] = (float)w;
			if (w > 0) {
				if (i < m->melb[b][0]) m->melb[b][0] = i;
				m->melb[b][1] = i;
			}
		}
	}
	for (int k = 0; k < NCEP; k++) {
		for (int n = 0; n < NMEL; n++)
			m->dct[k][n] = (float)(sqrt((k ? 2.0 : 1.0) / NMEL) * cos(M_PI * k * (n + 0.5) / NMEL));
		m->lifter[k] = (float)(1.0 + 11.0 * sin(M_PI * k / 22.0));
	}
	rfft_init(&m->fft, NFFT);
	m->nhist = 0;
}

/* push 160 samples; returns 1 and writes 40 coefficients when a new frame is complete.
 * Frame i covers samples [160 i, 160 i + 400) (Kaldi snip-edges), so frame 0 completes with the third push. */
static int mfcc_push(struct mfcc *m, const int16_t *pcm, float *out)
{
	float x[NFFT], re[NFFT / 2], im[NFFT / 2], pw[NFFT / 2], fb[NMEL];
	double mean = 0;

	memcpy(m->hist + m->nhist, pcm, RICE_FRAME_SAMPLES * sizeof *pcm);
	m->nhist += RICE_FRAME_SAMPLES;
	if (m->nhist < FL) return 0;
	for (int i = 0; i < FL; i++) mean += m->hist[i];
	mean /= FL;
	for (int i = 0; i < FL; i++) x[i] = (float)(m->hist[i] - mean);
	for (int i = FL - 1; i > 0; i--) x[i] -= 0.97f * x[i - 1];
	x[0] -= 0.97f * x[0];
	for (int i = 0; i < FL; i++) x[i] *= m->win[i];
	for (int i = FL; i < NFFT; i++) x[i] = 0;
	rfft(&m->fft, x, re, im);
	im[0] = 0;
	for (int i = 0; i < NFFT / 2; i++) pw[i] = re[i] * re[i] + im[i] * im[i];
	for (int b = 0; b < NMEL; b++) {
		int lo = m->melb[b][0];
		fb[b] = logf(fmaxf(dot(m->mel[b] + lo, pw + lo, m->melb[b][1] - lo + 1), 1.1920929e-07f));
	}
	for (int k = 0; k < NCEP; k++) out[k] = dot(m->dct[k], fb, NMEL) * m->lifter[k];
	m->nhist -= RICE_FRAME_SAMPLES;
	memmove(m->hist, m->hist + RICE_FRAME_SAMPLES, m->nhist * sizeof *m->hist);
	return 1;
}

/* ---------------------------------------------------------------- decoder */

struct token { float cost; int end, start, olabel, self; };

struct model {
	struct net net;
	struct fst fst;
	int *id2pdf, ntid, npdf;
	float prior[MAX_PDF];
	int min_self, max_self, left_ctx, right_ctx;
	int kw_start[4], kw_end[4], nkw;
	char version[64];
};

struct level {
	struct model *m;
	struct token *cur, *nxt;
	int64_t base;		/* global feature index of segment frame 0 */
	int64_t next_row;	/* next segment row to decode */
};

/* nothing in *m refers to data afterwards */
static int parse_model(struct model *m, const uint8_t *data, size_t n, const char *path)
{
	struct tlv_ctx c = { 0 };
	size_t used;

	c.min_self = 0; c.max_self = 10000;
	if (tlv_value(data, data + n, "", &c, &used) || used != n) {
		fprintf(stderr, "%s: bad model container\n", path);
		return -1;
	}
	if (!c.model.p || !c.fst.p || !c.am.p || !c.nprior || !c.kwseq[0]) {
		fprintf(stderr, "%s: incomplete model\n", path);
		return -1;
	}
	if (load_tm(c.model, &m->id2pdf, &m->ntid)) { fprintf(stderr, "%s: bad transition model\n", path); return -1; }
	if (load_fst(c.fst, &m->fst)) { fprintf(stderr, "%s: bad graph\n", path); return -1; }
	void *am = malloc(c.am.n);		/* a copy, for the alignment */
	if (!am) return -1;
	int bad = load_net((struct blob){ memcpy(am, c.am.p, c.am.n), c.am.n }, &m->net);
	free(am);
	if (bad) { fprintf(stderr, "%s: bad acoustic model\n", path); return -1; }
	m->npdf = c.nprior;
	memcpy(m->prior, c.prior, sizeof m->prior);
	if (m->net.c[m->net.ncomp - 1].dim != m->npdf) { fprintf(stderr, "%s: pdf count mismatch\n", path); return -1; }
	for (int i = 1; i < m->ntid; i++)
		if (m->id2pdf[i] < 0 || m->id2pdf[i] >= m->npdf) return -1;
	for (int i = 0; i < m->fst.first[m->fst.nstates]; i++)
		if (m->fst.arcs[i].ilabel >= m->ntid || m->fst.arcs[i].next < 0 || m->fst.arcs[i].next >= m->fst.nstates)
			return -1;
	m->min_self = c.min_self; m->max_self = c.max_self;
	m->left_ctx = c.left_ctx; m->right_ctx = c.right_ctx;
	{
		char *s = c.kwseq, *tok;
		int k = 0, v[8];
		while ((tok = strsep(&s, ",")) && k < 8) v[k++] = atoi(tok);
		m->nkw = k / 2;
		for (int i = 0; i < m->nkw; i++) { m->kw_start[i] = v[2 * i]; m->kw_end[i] = v[2 * i + 1]; }
	}
	snprintf(m->version, sizeof m->version, "%s", c.version);
	return 0;
}

static int load_model(struct model *m, const char *path)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data = NULL;
	long n = -1;
	int ret = -1;

	if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) && (data = malloc(n)) &&
	    fread(data, 1, n, f) == (size_t)n) ret = parse_model(m, data, n, path);
	else perror(path);
	if (f) fclose(f);
	free(data);
	return ret;
}

static void level_reset(struct level *l, int64_t base)
{
	int n = l->m->fst.nstates;
	for (int s = 0; s < n; s++) l->cur[s] = (struct token){ INFINITY, 0, 0, 0, 0 };
	l->cur[l->m->fst.start].cost = 0;
	l->base = base;
	l->next_row = 0;
	net_reset(&l->m->net);
}

/* one frame of token passing (stock ProcessEmittingViterbi + ProcessNonemittingViterbi + IsKeyword) */
static int level_step(struct level *l, const float *ll, int *start_frames, float *score)
{
	const struct model *m = l->m;
	const struct fst *f = &m->fst;
	struct token *cur = l->cur, *nxt = l->nxt;
	int n = f->nstates, best = 0;

	for (int s = 0; s < n; s++) nxt[s] = (struct token){ INFINITY, 0, 0, 0, 0 };
	for (int s = 0; s < n; s++) {
		const struct token *t = &cur[s];
		for (int a = f->first[s]; a < f->first[s + 1]; a++) {
			const struct arc *arc = &f->arcs[a];
			float l_, cost;
			if (!arc->ilabel) continue;
			l_ = ll[m->id2pdf[arc->ilabel]];
			if (s != f->start) {
				if (arc->next != f->start && l_ <= -1000.0f) break;
				if (arc->next == s ? t->self >= m->max_self : t->self <= m->min_self) break;
			}
			cost = (t->cost - l_) + arc->weight;
			if (cost <= nxt[arc->next].cost) {
				struct token *d = &nxt[arc->next];
				*d = *t;
				d->cost = cost;
				d->self = arc->next == s ? t->self + 1 : 1;
				if (d->start) d->start++;
				if (d->end) d->end++;
				for (int k = 0; k < m->nkw; k++) {
					if (arc->olabel == m->kw_start[k]) d->start = 1;
					if (arc->olabel == m->kw_end[k]) { d->olabel = arc->olabel; d->end = 1; }
				}
			}
		}
	}
	for (int s = 0; s < n; s++)
		for (int a = f->first[s]; a < f->first[s + 1]; a++) {
			const struct arc *arc = &f->arcs[a];
			if (arc->ilabel) continue;
			if (arc->weight + nxt[s].cost <= nxt[arc->next].cost) {
				nxt[arc->next] = nxt[s];
				nxt[arc->next].cost = arc->weight + nxt[s].cost;
			}
		}
	for (int s = 1; s < n; s++) if (nxt[s].cost < nxt[best].cost) best = s;
	{
		float b = nxt[best].cost;
		for (int s = 0; s < n; s++) nxt[s].cost -= b;
	}
	l->cur = nxt; l->nxt = cur;
	if (nxt[best].end < 1) return 0;
	*start_frames = nxt[best].start;
	*score = n > 1 ? nxt[1].cost : 0;
	return 1;
}

/* ---------------------------------------------------------------- cascade */

struct rice {
	struct model m[2];
	struct level lv[2];
	struct mfcc mfcc;
	float feat[FEAT_RING][NCEP];
	int64_t nfeat;		/* features computed so far */
	int64_t pkg;		/* 10 ms packages consumed */
	int pending;		/* L1 fired, waiting for L2 */
	int64_t pending_pkg, last_l1_feat;
	struct rice_event l1ev;
};

struct fa { struct rice *r; int64_t base; };

static const float *feat_global(void *arg, int64_t t)
{
	struct fa *a = arg;
	return a->r->feat[(a->base + t) % FEAT_RING];
}

/* decode every row of level i whose right context is available; returns 1 on a keyword hit */
static int level_run(struct rice *r, int i, int64_t *end_feat, int *start_frames, float *score)
{
	struct level *l = &r->lv[i];
	struct model *m = l->m;
	struct fa fa = { r, l->base };

	while (l->base + l->next_row + m->right_ctx < r->nfeat) {
		float ll[MAX_PDF];
		const float *y = net_get(&m->net, m->net.ncomp - 1, l->next_row, feat_global, &fa);
		int64_t row = l->next_row++;
		for (int k = 0; k < m->npdf; k++) ll[k] = (y[k] - m->prior[k]) * 0.1f;
		if (level_step(l, ll, start_frames, score)) {
			*end_feat = l->base + row;
			return 1;
		}
	}
	return 0;
}

static void fill_event(struct rice_event *ev, enum rice_event_type type, int64_t end_feat, int start_frames,
		       int left_ctx, float score)
{
	ev->type = type;
	ev->end_frame = end_feat + FEAT_DELAY;
	ev->start_frame = ev->end_frame - (start_frames + left_ctx);
	if (ev->start_frame < 0) ev->start_frame = 0;
	ev->score = score;
}

struct rice *rice_new(const char *l1, const char *l2)
{
	struct rice *r = calloc(1, sizeof *r);
	const char *path[2] = { l1, l2 };

	if (!r) return NULL;
	for (int i = 0; i < 2; i++) {
		if (load_model(&r->m[i], path[i])) { rice_free(r); return NULL; }
		r->lv[i].m = &r->m[i];
		r->lv[i].cur = calloc(r->m[i].fst.nstates, sizeof(struct token));
		r->lv[i].nxt = calloc(r->m[i].fst.nstates, sizeof(struct token));
	}
	mfcc_init(&r->mfcc, 20, -200);	/* both models: --low-freq 20 --high-freq -200 */
	rice_reset(r);
	return r;
}

void rice_reset(struct rice *r)
{
	r->mfcc.nhist = 0;
	r->pkg = r->nfeat = 0;
	r->pending = 0;
	r->last_l1_feat = -1;
	for (int i = 0; i < 2; i++) level_reset(&r->lv[i], 0);
}

void rice_free(struct rice *r)
{
	if (!r) return;
	for (int i = 0; i < 2; i++) {
		struct model *m = &r->m[i];
		for (int k = 0; k < m->net.ncomp; k++) {
			affine_free(&m->net.c[k].affine);
			free(m->net.c[k].cache);
			free(m->net.c[k].tag);
		}
		free(m->fst.first); free(m->fst.arcs); free(m->id2pdf);
		free(r->lv[i].cur); free(r->lv[i].nxt);
	}
	free(r);
}

const char *rice_version(const struct rice *r, int level) { return r->m[level ? 1 : 0].version; }

int rice_process(struct rice *r, const int16_t *pcm, struct rice_event *ev)
{
	int64_t end;
	int sf, fired = 0;
	float score;

	r->pkg++;
	if (!mfcc_push(&r->mfcc, pcm, r->feat[r->nfeat % FEAT_RING]))
		return 0;
	r->nfeat++;

	if (level_run(r, 0, &end, &sf, &score)) {
		/* L1 hit: re-decode with L2 from 30 frames before the keyword start (stock PaddyEngineImpl::ProcessTask) */
		int64_t seg = end - sf - r->m[0].left_ctx - PRE_FRAMES + FEAT_DELAY - 2;
		if (seg < 0) seg = 0;
		if (seg <= r->last_l1_feat) seg = r->last_l1_feat + 1;
		if (seg < r->nfeat - FEAT_RING) seg = r->nfeat - FEAT_RING;
		fill_event(&r->l1ev, RICE_SUSPECT, end, sf, r->m[0].left_ctx, score);
		r->pending = 1;
		r->pending_pkg = r->pkg;
		r->last_l1_feat = end;
		level_reset(&r->lv[1], seg);
		level_reset(&r->lv[0], r->nfeat);	/* L1 starts over on fresh context */
	}
	if (r->pending && level_run(r, 1, &end, &sf, &score)) {
		fill_event(ev, RICE_WAKEUP, end, sf, r->m[1].left_ctx, score);
		r->pending = 0;
		fired = 1;
	} else if (r->pending && r->pkg - r->pending_pkg > CONFIRM_FRAMES) {
		*ev = r->l1ev;
		r->pending = 0;
		fired = 1;
	}
	return fired;
}
