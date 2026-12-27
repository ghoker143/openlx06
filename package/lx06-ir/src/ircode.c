#include "ircode.h"
#include <stdlib.h>
#include <string.h>

int ircode_window(int length)
{
	if (length > 0x800 && length <= 0x1000) return 12;
	if (length > 0x1000 && length <= 0x2000) return 13;
	if (length > 0x2000 && length <= 0x4000) return 14;
	if (length <= 0x4000) return 11;
	return 15;
}

static int b64val(int c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+' || c == '-') return 62;
	if (c == '/' || c == '_') return 63;
	return -1;
}

static uint8_t *b64decode(const char *s, size_t *n)
{
	size_t len = strlen(s);
	uint8_t *out = malloc(len * 3 / 4 + 3);
	if (!out) return NULL;
	uint32_t acc = 0;
	int bits = 0;
	*n = 0;
	for (; *s; s++) {
		int v = b64val((unsigned char)*s);
		if (v < 0) {
			if (*s == '=' || *s == '\n' || *s == '\r' || *s == ' ') continue;
			free(out);
			return NULL;
		}
		acc = acc << 6 | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[(*n)++] = (uint8_t)(acc >> bits);
		}
	}
	return out;
}

struct bits { const uint8_t *p; size_t n, pos; };

/* next k bits, MSB first; -1 at the end of input */
static long getbits(struct bits *b, int k)
{
	long v = 0;
	for (int i = 0; i < k; i++) {
		if (b->pos >= b->n * 8) return -1;
		v = v << 1 | (b->p[b->pos >> 3] >> (7 - (b->pos & 7)) & 1);
		b->pos++;
	}
	return v;
}

/* heatshrink: tag 1 = literal byte; tag 0 = back reference (index-1 in window bits, count-1 in lookahead
 * bits); trailing padding bits are zero and end the stream */
static char *unshrink(const uint8_t *in, size_t n, int window, int lookahead)
{
	struct bits b = { in, n, 0 };
	size_t cap = n * 4 + 64, len = 0;
	char *out = malloc(cap + 1);
	if (!out) return NULL;
	for (;;) {
		long tag = getbits(&b, 1);
		if (tag < 0) break;
		if (tag) {
			long c = getbits(&b, 8);
			if (c < 0) break;
			if (len == cap) {
				char *o = realloc(out, (cap *= 2) + 1);
				if (!o) { free(out); return NULL; }
				out = o;
			}
			out[len++] = (char)c;
		} else {
			long idx = getbits(&b, window), cnt = getbits(&b, lookahead);
			if (idx < 0 || cnt < 0) break;
			idx++;
			cnt++;
			if ((size_t)idx > len) { free(out); return NULL; }
			while (len + (size_t)cnt > cap) {
				char *o = realloc(out, (cap *= 2) + 1);
				if (!o) { free(out); return NULL; }
				out = o;
			}
			for (long i = 0; i < cnt; i++, len++) out[len] = out[len - (size_t)idx];
		}
	}
	out[len] = 0;
	return out;
}

char *ircode_decode(const char *b64, int window)
{
	size_t n;
	uint8_t *raw = b64 ? b64decode(b64, &n) : NULL;
	if (!raw) return NULL;
	char *s = unshrink(raw, n, window, 4);
	free(raw);
	return s;
}

struct bitw { uint8_t *p; size_t n, cap; int bit; };

static int putbits(struct bitw *w, unsigned v, int k)
{
	for (int i = k - 1; i >= 0; i--) {
		if (!w->bit) {
			if (w->n == w->cap) {
				uint8_t *p = realloc(w->p, w->cap = w->cap * 2 + 64);
				if (!p) return -1;
				w->p = p;
			}
			w->p[w->n++] = 0;
		}
		if (v >> i & 1) w->p[w->n - 1] |= (uint8_t)(0x80 >> w->bit);
		w->bit = (w->bit + 1) & 7;
	}
	return 0;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *ircode_encode(const char *text)
{
	const int W = 11, L = 4;
	const size_t win = (size_t)1 << W, maxlen = (size_t)1 << L;
	size_t n = strlen(text);
	struct bitw w = { 0 };
	int bad = 0;
	for (size_t i = 0; i < n && !bad;) {
		size_t best = 0, bidx = 0, lo = i > win ? i - win : 0;
		for (size_t j = i; j-- > lo;) {	/* nearest first: the shortest index for equal lengths */
			size_t l = 0;
			while (l < maxlen && i + l < n && text[j + l] == text[i + l]) l++;
			if (l > best) { best = l; bidx = i - j; if (l == maxlen) break; }
		}
		if (best >= 2) {	/* a reference is 16 bits, a literal 9: worth it from 2 bytes */
			bad |= putbits(&w, 0, 1) | putbits(&w, (unsigned)(bidx - 1), W) | putbits(&w, (unsigned)(best - 1), L);
			i += best;
		} else {
			bad |= putbits(&w, 1, 1) | putbits(&w, (unsigned char)text[i], 8);
			i++;
		}
	}
	char *out = bad ? NULL : malloc((w.n + 2) / 3 * 4 + 1);
	if (out) {
		size_t o = 0;
		for (size_t i = 0; i < w.n; i += 3) {
			uint32_t v = (uint32_t)w.p[i] << 16 | (i + 1 < w.n ? (uint32_t)w.p[i + 1] << 8 : 0) |
				     (i + 2 < w.n ? w.p[i + 2] : 0);
			out[o++] = B64[v >> 18 & 63];
			out[o++] = B64[v >> 12 & 63];
			out[o++] = i + 1 < w.n ? B64[v >> 6 & 63] : '=';
			out[o++] = i + 2 < w.n ? B64[v & 63] : '=';
		}
		out[o] = 0;
	}
	free(w.p);
	return out;
}

size_t ircode_parse(const char *s, const char **end, uint32_t *out, size_t max)
{
	size_t n = 0;
	while (*s && *s != '|') {
		if (*s >= '0' && *s <= '9') {
			unsigned long v = strtoul(s, (char **)&s, 10);
			if (n < max) out[n++] = (uint32_t)v;
		} else {
			s++;
		}
	}
	if (end) *end = *s == '|' ? s + 1 : s;
	return n;
}
