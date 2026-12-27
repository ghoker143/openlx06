/* Echo canceller: the algorithm of speexdsp 1.2.1 (libspeexdsp/mdf.c, floating point), with the arithmetic arranged
 * for this array. The result is that of one speex_echo_cancellation() per microphone, within rounding
 * (tests/test_aec.c); six of those took half a core of the speaker, most of it waiting for memory:
 *   - the spectra of the loudspeaker signal are the same for all microphones and kept once;
 *   - each block of a filter is loaded once per frame: adapted, measured, and applied with the foreground filter.
 *
 * The filter has two copies. The background one adapts all the time, the foreground one makes the output and gets a
 * copy of the background one when that is clearly better (Valin, "On Adjusting the Learning Rate in Frequency
 * Domain Echo Cancellation With Double-Talk"; Ouellet et al. for the two paths).
 *
 * Copyright (C) 2003-2008 Jean-Marc Valin
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
 * following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this list of conditions and the
 * following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
 * following disclaimer in the documentation and/or other materials provided with the distribution.
 *
 * 3. The name of the author may not be used to endorse or promote products derived from this software without
 * specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO
 * EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "aec.h"
#include "dsp.h"

#define F AFE_BLOCK			/* frame */
#define N (2 * F)			/* window */
#define M 32				/* blocks of the filter: 256 ms */
#define PREEMPH 0.9f
#define NOTCH 0.982f			/* DC filter radius at 16 kHz */
#define SPEC_AVERAGE ((float)F / AFE_RATE)
#define BETA0 (2.0f * F / AFE_RATE)
#define BETA_MAX (0.5f * F / AFE_RATE)
#define MIN_LEAK 0.005f

#define GROUP 4				/* blocks filtered at a time */
#define VECS (F / 4)

struct spec { union { float re[F]; v4f vre[VECS]; }; union { float im[F]; v4f vim[VECS]; }; };	/* rfft() / N */
struct block { struct spec bg, fg; };	/* background and foreground filter */

struct chan {
	int adapted, saturated, screwed_up;
	float notch[2], mem_d, mem_e;
	float sum_adapt, Pey, Pyy, Davg1, Davg2, Dvar1, Dvar2;
	float Eh[F + 1], Yh[F + 1], rate[F + 1];	/* smoothed error and echo spectra, learning rate */
	float prop[M];					/* share of each block in the learning rate */
	float bg_sq[M], fg_sq[M];			/* sum of the squares of each block of the filters */
	struct spec E;
};

struct aec {
	struct rfft fft;
	float window[N];
	float x[N], mem_x;
	struct spec X[M + 1];				/* ring: X[(head + j) % (M + 1)] is j frames old */
	int head, count;
	float power[F + 1];
	struct chan ch[AFE_MICS];
	struct block w[M / GROUP][AFE_MICS][GROUP];	/* in the order of use */
};

static struct block *filter(struct aec *a, int m, int j) { return &a->w[j / GROUP][m][j % GROUP]; }

static void to_spec(const struct aec *a, const float *t, struct spec *s)
{
	rfft(&a->fft, t, s->re, s->im);
	for (int k = 0; k < F; k++) { s->re[k] *= 1.0f / N; s->im[k] *= 1.0f / N; }
}

static void power_spectrum(const struct spec *s, float *ps)
{
	for (int k = 0; k < F; k++) ps[k] = s->re[k] * s->re[k] + s->im[k] * s->im[k];
	ps[0] = s->re[0] * s->re[0];
	ps[F] = s->im[0] * s->im[0];
}

static void chan_reset(struct aec *a, int m)
{
	struct chan *c = &a->ch[m];
	memset(c, 0, sizeof *c);
	c->Pey = c->Pyy = 1;
	for (int k = 0; k <= F; k++) c->rate[k] = 1;
	/* the first block adapts about 10 times as fast as the last one */
	float decay = expf(-2.4f / M), sum = 0;
	for (int j = 0; j < M; j++) sum += c->prop[j] = j ? c->prop[j - 1] * decay : 0.7f;
	for (int j = 0; j < M; j++) c->prop[j] *= 0.8f / sum;
	for (int j = 0; j < M; j++) memset(filter(a, m, j), 0, sizeof(struct block));
}

struct aec *aec_new(void)
{
	struct aec *a = calloc(1, sizeof *a);
	if (!a) return NULL;
	rfft_init(&a->fft, N);
	for (int n = 0; n < N; n++) a->window[n] = (float)(0.5 - 0.5 * cos(2 * M_PI * n / N));
	for (int m = 0; m < AFE_MICS; m++) chan_reset(a, m);
	return a;
}

void aec_free(struct aec *a) { free(a); }

/* w += p * g * conj(x): one gradient step */
static void adapt(struct spec *restrict w, const struct spec *restrict x, const struct spec *restrict g, float p)
{
	float w0 = w->re[0] + p * x->re[0] * g->re[0], wn = w->im[0] + p * x->im[0] * g->im[0];
	for (int k = 0; k < F; k++) {
		w->re[k] += p * (x->re[k] * g->re[k] + x->im[k] * g->im[k]);
		w->im[k] += p * (x->re[k] * g->im[k] - x->im[k] * g->re[k]);
	}
	w->re[0] = w0;
	w->im[0] = wn;
}

/* The same step for GROUP blocks, and in one pass over memory: bg += w.bg * x, fg += w.fg * x, sq = the sum of the
 * squares of each w.bg. x[i] is the spectrum for block i, x[i + 1] is one frame older. Two vectors at a time, to have
 * something to do while a multiplication is on its way. */
static void adapt_filter(struct block *restrict w, const struct spec *const *restrict x, const struct spec *restrict g,
			 const float *restrict p, struct spec *restrict bg, struct spec *restrict fg, float *restrict sq)
{
	float b0 = bg->re[0], bn = bg->im[0], f0 = fg->re[0], fn = fg->im[0], w0[GROUP], wn[GROUP];
	v4f s[GROUP] = { 0 };

	for (int i = 0; i < GROUP; i++) {	/* the two real bins */
		w0[i] = w[i].bg.re[0] + p[i] * x[i + 1]->re[0] * g->re[0];
		wn[i] = w[i].bg.im[0] + p[i] * x[i + 1]->im[0] * g->im[0];
		b0 += w0[i] * x[i]->re[0];
		bn += wn[i] * x[i]->im[0];
		f0 += w[i].fg.re[0] * x[i]->re[0];
		fn += w[i].fg.im[0] * x[i]->im[0];
	}
	for (int k = 0; k < VECS; k += 2) {
		v4f br0 = bg->vre[k], br1 = bg->vre[k + 1], bi0 = bg->vim[k], bi1 = bg->vim[k + 1];
		v4f fr0 = fg->vre[k], fr1 = fg->vre[k + 1], fi0 = fg->vim[k], fi1 = fg->vim[k + 1];
		v4f gr0 = g->vre[k], gr1 = g->vre[k + 1], gi0 = g->vim[k], gi1 = g->vim[k + 1];
		v4f xr0 = x[0]->vre[k], xr1 = x[0]->vre[k + 1], xi0 = x[0]->vim[k], xi1 = x[0]->vim[k + 1];
#pragma GCC unroll 4
		for (int i = 0; i < GROUP; i++) {
			struct block *b = &w[i];
			v4f or0 = x[i + 1]->vre[k], or1 = x[i + 1]->vre[k + 1];
			v4f oi0 = x[i + 1]->vim[k], oi1 = x[i + 1]->vim[k + 1];
			v4f dr0 = or0 * gr0, dr1 = or1 * gr1, di0 = or0 * gi0, di1 = or1 * gi1;
			v4f vr0 = b->fg.vre[k], vr1 = b->fg.vre[k + 1], vi0 = b->fg.vim[k], vi1 = b->fg.vim[k + 1];
			dr0 += oi0 * gi0;
			dr1 += oi1 * gi1;
			di0 -= oi0 * gr0;
			di1 -= oi1 * gr1;
			if (k % 4 == 0) {	/* a cache line of the next microphone */
				__builtin_prefetch(&b[GROUP].bg.vre[k], 1);
				__builtin_prefetch(&b[GROUP].bg.vim[k], 1);
				__builtin_prefetch(&b[GROUP].fg.vre[k]);
				__builtin_prefetch(&b[GROUP].fg.vim[k]);
			}
			fr0 += vr0 * xr0;
			fr1 += vr1 * xr1;
			fi0 += vr0 * xi0;
			fi1 += vr1 * xi1;
			dr0 = b->bg.vre[k] + dr0 * p[i];
			dr1 = b->bg.vre[k + 1] + dr1 * p[i];
			di0 = b->bg.vim[k] + di0 * p[i];
			di1 = b->bg.vim[k + 1] + di1 * p[i];
			fr0 -= vi0 * xi0;
			fr1 -= vi1 * xi1;
			fi0 += vi0 * xr0;
			fi1 += vi1 * xr1;
			b->bg.vre[k] = dr0;
			b->bg.vre[k + 1] = dr1;
			b->bg.vim[k] = di0;
			b->bg.vim[k + 1] = di1;
			br0 += dr0 * xr0;
			br1 += dr1 * xr1;
			bi0 += dr0 * xi0;
			bi1 += dr1 * xi1;
			s[i] += dr0 * dr0 + dr1 * dr1 + di0 * di0 + di1 * di1;
			br0 -= di0 * xi0;
			br1 -= di1 * xi1;
			bi0 += di0 * xr0;
			bi1 += di1 * xr1;
			xr0 = or0; xr1 = or1; xi0 = oi0; xi1 = oi1;
		}
		bg->vre[k] = br0; bg->vre[k + 1] = br1; bg->vim[k] = bi0; bg->vim[k + 1] = bi1;
		fg->vre[k] = fr0; fg->vre[k + 1] = fr1; fg->vim[k] = fi0; fg->vim[k + 1] = fi1;
	}
	bg->re[0] = b0;
	bg->im[0] = bn;
	fg->re[0] = f0;
	fg->im[0] = fn;
	for (int i = 0; i < GROUP; i++) {
		/* the vectors took the first bin for a complex one */
		sq[i] = v4_sum(s[i]) - w[i].bg.re[0] * w[i].bg.re[0] - w[i].bg.im[0] * w[i].bg.im[0]
			+ w0[i] * w0[i] + wn[i] * wn[i];
		w[i].bg.re[0] = w0[i];
		w[i].bg.im[0] = wn[i];
	}
}

/* The product of two spectra is a circular convolution: keep the half of the window that is a linear one */
static void constrain(const struct aec *a, struct spec *w)
{
	float t[N];
	rfft_inverse(&a->fft, w->re, w->im, t);
	memset(t + F, 0, F * sizeof *t);
	to_spec(a, t, w);
}

static void proportional_rates(struct chan *c)
{
	float max = 1, sum = 1;
	for (int j = 0; j < M; j++) {
		c->prop[j] = sqrtf(1 + c->bg_sq[j]);
		if (c->prop[j] > max) max = c->prop[j];
	}
	for (int j = 0; j < M; j++) sum += c->prop[j] += 0.1f * max;
	for (int j = 0; j < M; j++) c->prop[j] = 0.99f * c->prop[j] / sum;
}

/* What follows the filters, for one microphone. in: its signal after pre-emphasis; Yf, Yb: outputs of the two filters;
 * Sxx, a->power: energy and smoothed spectrum of the loudspeaker signal */
static void finish(struct aec *a, int m, const float *in, const struct spec *Yf, const struct spec *Yb, float Sxx,
		   const int16_t *mic, int16_t *out)
{
	struct chan *c = &a->ch[m];
	float tf[N], tb[N], d[F], *yf = tf + F, *yb = tb + F, e[N], *err = e + F;

	rfft_inverse(&a->fft, Yf->re, Yf->im, tf);
	rfft_inverse(&a->fft, Yb->re, Yb->im, tb);
	for (int n = 0; n < F; n++) d[n] = in[n] - yf[n];
	float Sff = dot(d, d, F);
	for (int n = 0; n < F; n++) d[n] = yf[n] - yb[n];
	float Dbf = 10 + dot(d, d, F);
	for (int n = 0; n < F; n++) err[n] = in[n] - yb[n];
	float See = dot(err, err, F);

	/* is the background filter significantly better, or worse? */
	float diff = Sff - See;
	c->Davg1 = 0.6f * c->Davg1 + 0.4f * diff;
	c->Davg2 = 0.85f * c->Davg2 + 0.15f * diff;
	c->Dvar1 = 0.36f * c->Dvar1 + 0.16f * Sff * Dbf;
	c->Dvar2 = 0.7225f * c->Dvar2 + 0.0225f * Sff * Dbf;
	float d0 = diff * fabsf(diff), d1 = c->Davg1 * fabsf(c->Davg1), d2 = c->Davg2 * fabsf(c->Davg2);
	if (d0 > Sff * Dbf || d1 > 0.5f * c->Dvar1 || d2 > 0.25f * c->Dvar2) {
		c->Davg1 = c->Davg2 = c->Dvar1 = c->Dvar2 = 0;
		for (int j = 0; j < M; j++) filter(a, m, j)->fg = filter(a, m, j)->bg;
		memcpy(c->fg_sq, c->bg_sq, sizeof c->fg_sq);
		for (int n = 0; n < F; n++) yf[n] = a->window[n + F] * yf[n] + a->window[n] * yb[n];
	} else if (-d0 > 4 * Sff * Dbf || -d1 > 4 * c->Dvar1 || -d2 > 4 * c->Dvar2) {
		c->Davg1 = c->Davg2 = c->Dvar1 = c->Dvar2 = 0;
		for (int j = 0; j < M; j++) filter(a, m, j)->bg = filter(a, m, j)->fg;
		memcpy(c->bg_sq, c->fg_sq, sizeof c->bg_sq);
		memcpy(yb, yf, F * sizeof *yb);
		for (int n = 0; n < F; n++) err[n] = in[n] - yb[n];
		See = Sff;
	}

	for (int n = 0; n < F; n++) {
		float v = in[n] - yf[n] + PREEMPH * c->mem_e;
		if ((mic[n] <= -32000 || mic[n] >= 32000) && !c->saturated) c->saturated = 1;
		out[n] = v < -32767.5f ? -32768 : v > 32766.5f ? 32767 : (int16_t)floorf(0.5f + v);
		c->mem_e = v;
	}

	float Sey = dot(err, yb, F), Syy = dot(yb, yb, F), Sdd = dot(in, in, F);
	struct spec Y;
	float Rf[F + 1], Yp[F + 1];
	memset(e, 0, F * sizeof *e);
	memset(tb, 0, F * sizeof *tb);
	to_spec(a, e, &c->E);
	to_spec(a, tb, &Y);
	power_spectrum(&c->E, Rf);
	power_spectrum(&Y, Yp);

	if (!(Syy >= 0 && Sxx >= 0 && See >= 0) || !(Sff < N * 1e9 && Syy < N * 1e9 && Sxx < N * 1e9)) {
		c->screwed_up += 50;
		memset(out, 0, F * sizeof *out);
	} else if (Sff > Sdd + N * 10000.0f) {
		c->screwed_up++;	/* adds more than it removes: may still improve */
	} else {
		c->screwed_up = 0;
	}
	if (c->screwed_up >= 50) { chan_reset(a, m); return; }

	if (See < N * 100) See = N * 100;

	/* leakage: regression of the error's power on the echo's */
	float Pey = 1, Pyy = 1;
	for (int k = 0; k <= F; k++) {
		float eh = Rf[k] - c->Eh[k], yh = Yp[k] - c->Yh[k];
		Pey += eh * yh;
		Pyy += yh * yh;
		c->Eh[k] = (1 - SPEC_AVERAGE) * c->Eh[k] + SPEC_AVERAGE * Rf[k];
		c->Yh[k] = (1 - SPEC_AVERAGE) * c->Yh[k] + SPEC_AVERAGE * Yp[k];
	}
	Pyy = sqrtf(Pyy);
	Pey /= Pyy;
	float alpha = fminf(BETA0 * Syy, BETA_MAX * See) / See;
	c->Pey = (1 - alpha) * c->Pey + alpha * Pey;
	c->Pyy = fmaxf((1 - alpha) * c->Pyy + alpha * Pyy, 1);
	c->Pey = fminf(fmaxf(c->Pey, MIN_LEAK * c->Pyy), c->Pyy);
	float leak = c->Pey / c->Pyy;

	/* residual to error ratio, at least what of y is in e */
	float rer = (0.0001f * Sxx + 3 * leak * Syy) / See;
	rer = fminf(fmaxf(rer, Sey * Sey / (1 + See * Syy)), 0.5f);

	if (!c->adapted && c->sum_adapt > M && leak * Syy > 0.03f * Syy) c->adapted = 1;
	if (c->adapted) {
		for (int k = 0; k <= F; k++) {
			float r = leak * Yp[k], ek = Rf[k] + 1;
			r = r > 0.5f * ek ? 0.5f * ek : r;
			c->rate[k] = (0.7f * r + 0.3f * rer * ek) / (ek * (a->power[k] + 10));
		}
	} else {
		float rate = Sxx > N * 1000 ? fminf(0.25f * Sxx, 0.25f * See) / See : 0;
		for (int k = 0; k <= F; k++) c->rate[k] = rate / (a->power[k] + 10);
		c->sum_adapt += rate;
	}
}

void aec_run(struct aec *a, const int16_t mic[AFE_MICS][AFE_BLOCK], const int16_t ref[AFE_BLOCK],
	     int16_t out[AFE_MICS][AFE_BLOCK])
{
	float in[AFE_MICS][F], step[AFE_MICS][M];
	struct spec Yf[AFE_MICS], Yb[AFE_MICS], G[AFE_MICS];	/* G: error weighted by the learning rate */

	a->count++;
	memcpy(a->x, a->x + F, F * sizeof *a->x);
	for (int n = 0; n < F; n++) {
		a->x[F + n] = ref[n] - PREEMPH * a->mem_x;
		a->mem_x = ref[n];
	}
	a->head = (a->head + M) % (M + 1);
	to_spec(a, a->x, &a->X[a->head]);

	memset(Yf, 0, sizeof Yf);
	memset(Yb, 0, sizeof Yb);
	for (int m = 0; m < AFE_MICS; m++) {
		struct chan *c = &a->ch[m];
		const float den = NOTCH * NOTCH + 0.7f * (1 - NOTCH) * (1 - NOTCH);
		for (int n = 0; n < F; n++) {
			float v = mic[m][n], y = c->notch[0] + v;
			c->notch[0] = c->notch[1] + 2 * (NOTCH * y - v);
			c->notch[1] = v - den * y;
			y *= NOTCH;
			in[m][n] = y - PREEMPH * c->mem_d;
			c->mem_d = y;
		}
		if (c->adapted) proportional_rates(c);
		for (int j = 0; j < M; j++) step[m][j] = c->saturated ? 0 : c->prop[j];
		if (c->saturated) c->saturated--;
		for (int k = 0; k < F; k++) {
			G[m].re[k] = c->rate[k] * c->E.re[k];
			G[m].im[k] = c->rate[k] * c->E.im[k];
		}
		G[m].im[0] = c->rate[F] * c->E.im[0];
	}

	for (int j = 0; j < M; j += GROUP) {
		const struct spec *x[GROUP + 1];
		for (int i = 0; i <= GROUP; i++) x[i] = &a->X[(a->head + j + i) % (M + 1)];
		for (int m = 0; m < AFE_MICS; m++) {
			struct block *w = a->w[j / GROUP][m];
			for (int i = 0; i < GROUP; i++)
				if (j + i == 0 || a->count % (M - 1) == j + i - 1) {	/* two of them per frame */
					adapt(&w[i].bg, x[i + 1], &G[m], step[m][j + i]);
					constrain(a, &w[i].bg);
					step[m][j + i] = 0;
				}
			adapt_filter(w, x, &G[m], &step[m][j], &Yb[m], &Yf[m], &a->ch[m].bg_sq[j]);
		}
	}

	float Xf[F + 1], Sxx = 2 * dot(a->x + F, a->x + F, F);
	power_spectrum(&a->X[a->head], Xf);
	for (int k = 0; k <= F; k++) a->power[k] = (1 - 0.35f / M) * a->power[k] + 1 + 0.35f / M * Xf[k];
	for (int m = 0; m < AFE_MICS; m++) finish(a, m, in[m], &Yf[m], &Yb[m], Sxx, mic[m], out[m]);
}
