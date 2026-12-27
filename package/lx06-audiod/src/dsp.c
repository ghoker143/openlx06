/* See dsp.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "dsp.h"

float dot(const float *a, const float *b, int n)
{
	v4f s0 = { 0 }, s1 = s0, s2 = s0, s3 = s0;
	int i = 0;
	for (; i + 16 <= n; i += 16) {
		s0 += v4_load(a + i) * v4_load(b + i);
		s1 += v4_load(a + i + 4) * v4_load(b + i + 4);
		s2 += v4_load(a + i + 8) * v4_load(b + i + 8);
		s3 += v4_load(a + i + 12) * v4_load(b + i + 12);
	}
	float s = v4_sum((s0 + s1) + (s2 + s3));
	for (; i < n; i++) s += a[i] * b[i];
	return s;
}

#define ROWS 8
#define PREFETCH 1024		/* bytes ahead, measured */

int affine_init(struct affine *a, const void *w, const void *b, int in, int out)
{
	int blocks = (out + ROWS - 1) / ROWS;
	size_t size = (size_t)blocks * ROWS * (in + 1) * sizeof(float);
	*a = (struct affine){ in, out, aligned_alloc(64, (size + 63) / 64 * 64) };
	if (!a->w) return -1;
	float *p = a->w;
	for (int o = 0; o < blocks * ROWS; o += ROWS)
		for (int i = 0; i <= in; i++)		/* the last column is b */
			for (int r = o; r < o + ROWS; r++, p++) {
				size_t at = i < in ? (size_t)r * in + i : (size_t)r;
				if (r < out) memcpy(p, (const char *)(i < in ? w : b) + at * sizeof *p, sizeof *p);
				else *p = 0;
			}
	return 0;
}

void affine_free(struct affine *a)
{
	free(a->w);
	a->w = NULL;
}

void affine_run(const struct affine *a, const float *x, float *y)
{
	const float *w = a->w;
	for (int o = 0; o < a->out; o += ROWS) {
		v4f s0 = { 0 }, s1 = s0, t0 = s0, t1 = s0;
		int i = 0;
		for (; i + 2 <= a->in; i += 2, w += 2 * ROWS) {
			__builtin_prefetch((const char *)w + PREFETCH);
			s0 += v4_load(w) * x[i];
			s1 += v4_load(w + 4) * x[i];
			t0 += v4_load(w + 8) * x[i + 1];
			t1 += v4_load(w + 12) * x[i + 1];
		}
		if (i < a->in) {
			s0 += v4_load(w) * x[i];
			s1 += v4_load(w + 4) * x[i];
			w += ROWS;
		}
		s0 += t0 + v4_load(w);
		s1 += t1 + v4_load(w + 4);
		w += ROWS;
		for (int r = 0; r < ROWS && o + r < a->out; r++) y[o + r] = r < 4 ? s0[r] : s1[r - 4];
	}
}

/* ---- FFT: Stockham radix-4 (no bit reversal) on n / 2 complex points, then the split of the real spectrum ---- */

void rfft_init(struct rfft *f, int n)
{
	f->n = n;
	for (int k = 0; k < n / 2; k++) {
		f->twr[k] = (float)cos(2 * M_PI * k / n);
		f->twi[k] = (float)-sin(2 * M_PI * k / n);
	}
	int at = 0;
	for (int m = n / 2; m >= 4; at += m / 4, m /= 4)
		for (int p = 0; p < m / 4; p++)
			for (int r = 0; r < 3; r++) {
				f->w[r][0][at + p] = (float)cos(2 * M_PI * p * (r + 1) / m);
				f->w[r][1][at + p] = (float)-sin(2 * M_PI * p * (r + 1) / m);
			}
}

#define BUTTERFLY4(i0, i1, i2, i3, o0, o1, o2, o3, W1R, W1I, W2R, W2I, W3R, W3I) do { \
	float ar = xr[i0] + xr[i2], ai = xi[i0] + xi[i2], br = xr[i1] + xr[i3], bi = xi[i1] + xi[i3]; \
	float cr = xr[i0] - xr[i2], ci = xi[i0] - xi[i2], dr = xi[i1] - xi[i3], di = xr[i3] - xr[i1]; \
	float er = cr + dr, ei = ci + di, fr = ar - br, fi = ai - bi, gr = cr - dr, gi = ci - di; \
	yr[o0] = ar + br;		yi[o0] = ai + bi; \
	yr[o1] = er * W1R - ei * W1I;	yi[o1] = er * W1I + ei * W1R; \
	yr[o2] = fr * W2R - fi * W2I;	yi[o2] = fr * W2I + fi * W2R; \
	yr[o3] = gr * W3R - gi * W3I;	yi[o3] = gr * W3I + gi * W3R; \
} while (0)

/* first pass: the butterflies are the vector, outputs interleaved by 4 */
static void pass_first(const struct rfft *f, int q, const float *restrict xr, const float *restrict xi,
		       float *restrict yr, float *restrict yi)
{
	const float *w1r = f->w[0][0], *w1i = f->w[0][1], *w2r = f->w[1][0], *w2i = f->w[1][1];
	const float *w3r = f->w[2][0], *w3i = f->w[2][1];
	for (int p = 0; p < q; p++)
		BUTTERFLY4(p, p + q, p + 2 * q, p + 3 * q, 4 * p, 4 * p + 1, 4 * p + 2, 4 * p + 3,
			   w1r[p], w1i[p], w2r[p], w2i[p], w3r[p], w3i[p]);
}

/* later passes: s >= 4 transforms side by side are the vector */
static void pass(const struct rfft *f, int at, int q, int s, const float *restrict xr, const float *restrict xi,
		 float *restrict yr, float *restrict yi)
{
	for (int p = 0; p < q; p++, xr += s, xi += s, yr += 4 * s, yi += 4 * s) {
		float w1r = f->w[0][0][at + p], w1i = f->w[0][1][at + p], w2r = f->w[1][0][at + p];
		float w2i = f->w[1][1][at + p], w3r = f->w[2][0][at + p], w3i = f->w[2][1][at + p];
#pragma GCC ivdep
		for (int i = 0; i < s; i++)
			BUTTERFLY4(i, i + s * q, i + 2 * s * q, i + 3 * s * q, i, i + s, i + 2 * s, i + 3 * s,
				   w1r, w1i, w2r, w2i, w3r, w3i);
	}
}

static void pass2(int s, const float *restrict xr, const float *restrict xi, float *restrict yr, float *restrict yi)
{
#pragma GCC ivdep
	for (int i = 0; i < s; i++) {
		yr[i] = xr[i] + xr[i + s];
		yi[i] = xi[i] + xi[i + s];
		yr[i + s] = xr[i] - xr[i + s];
		yi[i + s] = xi[i] - xi[i + s];
	}
}

#define HALF (RFFT_MAX / 2 + 4)

/* m = 128 = 4 * 4 * 4 * 2 or 256 = 4 * 4 * 4 * 4: four passes either way, the result is back in a */
static void cfft(const struct rfft *f, float *ar, float *ai)
{
	float br[HALF], bi[HALF];
	int m = f->n / 2;
	if (m != 128 && m != 256) return;
	pass_first(f, m / 4, ar, ai, br, bi);
	pass(f, m / 4, m / 16, 4, br, bi, ar, ai);
	pass(f, m / 4 + m / 16, m / 64, 16, ar, ai, br, bi);
	if (m == 128) pass2(64, br, bi, ar, ai);
	else pass(f, m / 4 + m / 16 + m / 64, 1, 64, br, bi, ar, ai);
}

void rfft(const struct rfft *f, const float *x, float *restrict re, float *restrict im)
{
	float zr[HALF], zi[HALF];
	int m = f->n / 2;
	for (int k = 0; k < m; k++) {
		zr[k] = x[2 * k];
		zi[k] = x[2 * k + 1];
	}
	cfft(f, zr, zi);
	zr[m] = zr[0];
	zi[m] = zi[0];
	for (int k = 0; k < m; k++) {
		float er = zr[k] + zr[m - k], ei = zi[k] - zi[m - k], or = zi[k] + zi[m - k], oi = zr[m - k] - zr[k];
		re[k] = 0.5f * (er + f->twr[k] * or - f->twi[k] * oi);
		im[k] = 0.5f * (ei + f->twr[k] * oi + f->twi[k] * or);
	}
	im[0] = zr[0] - zi[0];
}

void rfft_inverse(const struct rfft *f, const float *re, const float *im, float *restrict x)
{
	float yr[HALF], yi[HALF], zr[HALF], zi[HALF];
	int m = f->n / 2;
	for (int k = 0; k < m; k++) {
		yr[k] = re[k];
		yi[k] = im[k];
	}
	yr[m] = im[0];
	yi[0] = yi[m] = 0;
	for (int k = 0; k < m; k++) {
		float er = yr[k] + yr[m - k], ei = yi[k] - yi[m - k], dr = yr[k] - yr[m - k], di = yi[k] + yi[m - k];
		float or = dr * f->twr[k] + di * f->twi[k], oi = di * f->twr[k] - dr * f->twi[k];
		zr[k] = er - oi;
		zi[k] = ei + or;
	}
	cfft(f, zi, zr);	/* parts swapped: the inverse */
	for (int k = 0; k < m; k++) {
		x[2 * k] = zr[k];
		x[2 * k + 1] = zi[k];
	}
}
