/* Stock DNN VAD: see dnnvad.h. Field names in comments refer to the stock post-process struct (int[53]). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dnnvad.h"
#include "dsp.h"

#define N 512
#define BINS (N / 2 + 1)
#define CTX 7
#define IN (CTX * BINS)		/* 1799 */
#define HID 64
#define LAYERS 4
#define FLAGS 10

struct dnnvad {
	struct affine layer[LAYERS];
	float win[N];
	struct rfft fft;
	float frame[N];			/* previous hop, current hop (scaled samples) */
	float feat[IN];			/* CTX frames, oldest first */
	int16_t pend[DNNVAD_HOP];
	int npend;
	float prob;

	/* post process */
	int cnt;			/* [0]  hops seen, saturates at 31 */
	float upper, lower;		/* [1], [2] */
	float prev;			/* [4]  previous probability */
	float last[10];			/* [5..0xe] last 10 combined scores */
	float onset[20];		/* [0xf..0x22] scores at speech onsets, newest last */
	int nonset;			/* [0x23] */
	int state;			/* [0x26] 0 idle, 1 rising, 2 speech, 3 end */
	int run;			/* [0x27] */
	int sil;			/* [0x29] */
	short flags[FLAGS];		/* [0x2c..] decisions, flags[0] is output (9 hops late) */
};

#define HANGOVER 8		/* [0x24] */
#define MIN_SPEECH 5		/* [0x25] */
#define RUN_CAP 8		/* [0x28] */
#define WARMUP 10		/* [0x31] */
#define ADAPT 30		/* [0x32] */
#define NORM 1.9f		/* [3] */

struct dnnvad *dnnvad_new(const char *path)
{
	static const int dim[LAYERS + 1] = { IN, HID, HID, HID, 1 };
	size_t total = 0;
	for (int i = 0; i < LAYERS; i++) total += (size_t)(dim[i] + 1) * dim[i + 1];
	struct dnnvad *v = calloc(1, sizeof *v);
	float *blob = malloc(total * sizeof *blob), *p = blob;
	FILE *f = fopen(path, "rb");
	int ok = v && blob && f && fread(blob, sizeof *blob, total, f) == total && fgetc(f) == EOF;
	for (int i = 0; ok && i < LAYERS; i++) {	/* weights, bias */
		size_t n = (size_t)dim[i] * dim[i + 1];
		ok = !affine_init(&v->layer[i], p, p + n, dim[i], dim[i + 1]);
		p += n + dim[i + 1];
	}
	if (f) fclose(f);
	free(blob);
	if (!ok) {
		fprintf(stderr, "%s: cannot load the DNN VAD weights\n", path);
		dnnvad_free(v);
		return NULL;
	}

	const float scale = 0.07017279501744347f;	/* 1 / sqrt(sum w^2) */
	for (int n = 0; n < N; n++) v->win[n] = (0.54f - 0.46f * cosf(2 * (float)M_PI * n / (N - 1))) * scale;
	rfft_init(&v->fft, N);
	v->cnt = 1;
	v->upper = 0.95f;
	v->lower = 0.8f;
	return v;
}

void dnnvad_free(struct dnnvad *v)
{
	if (!v) return;
	for (int i = 0; i < LAYERS; i++) affine_free(&v->layer[i]);
	free(v);
}

static float network(struct dnnvad *v)
{
	float x[N], re[BINS], im[BINS], h[LAYERS][HID], *f = v->feat + IN - BINS;
	for (int n = 0; n < N; n++) x[n] = v->frame[n] * v->win[n];
	rfft(&v->fft, x, re, im);
	re[BINS - 1] = im[0];
	im[0] = im[BINS - 1] = 0;
	memmove(v->feat, v->feat + BINS, (IN - BINS) * sizeof(float));
	for (int k = 0; k < BINS; k++) f[k] = sqrtf(re[k] * re[k] + im[k] * im[k]);
	for (int k = 249; k < BINS; k++) f[k] *= 1e-5f;
	for (int i = 0; i < LAYERS; i++) {
		affine_run(&v->layer[i], i ? h[i - 1] : v->feat, h[i]);
		for (int o = 0; i < LAYERS - 1 && o < HID; o++) h[i][o] = fmaxf(h[i][o], 0);
	}
	return 1 / (1 + expf(-h[LAYERS - 1][0]));
}

static float min10(const float *a)
{
	float m = a[0];
	for (int i = 1; i < 10; i++) m = fminf(m, a[i]);
	return m;
}

static void post(struct dnnvad *v, float p)
{
	float s = fminf(p + v->prev, NORM) / NORM;
	v->prev = p;

	/* thresholds: fixed while warming up, then from the recent minimum, then from speech onsets */
	if (v->cnt <= WARMUP) {
		v->lower = 0.8f;
		v->cnt++;
	} else if (v->cnt <= ADAPT) {
		v->cnt++;
		v->lower = fminf(min10(v->last) + 0.1f, 0.8f);
	} else if (!v->nonset) {
		v->lower = fminf(min10(v->last) + 0.1f, 0.8f);
	} else {
		float sum = 0;
		for (int i = 20 - v->nonset; i < 20; i++) sum += v->onset[i];
		v->upper = sum / v->nonset;
		v->lower = v->upper - 0.1f;
	}

	memmove(v->flags, v->flags + 1, (FLAGS - 1) * sizeof *v->flags);
	switch (v->state) {
	case 0:
	case 1:
		if (s >= v->upper) {
			memmove(v->onset, v->onset + 1, 19 * sizeof *v->onset);
			v->onset[19] = s;
			if (++v->nonset > 20) v->nonset = 20;
			int from = 8 - v->run;
			if (from < 0) from = 0;
			for (int i = from; i < FLAGS; i++) v->flags[i] = 1;	/* back-date the rising hops */
			v->state = 2;
			v->run++;
			v->sil = 0;
		} else if (s <= v->lower) {
			v->flags[FLAGS - 1] = 0;
			v->state = 0;
			v->run = 0;
		} else {
			v->state = 1;
			if (++v->run > RUN_CAP) v->run = RUN_CAP;
			v->flags[FLAGS - 1] = 0;
		}
		break;
	case 2:
		if (s > v->lower) {
			v->flags[FLAGS - 1] = 1;
			v->run++;
		} else if (++v->sil < HANGOVER) {
			v->flags[FLAGS - 1] = 1;
			v->run++;
		} else if (v->run < MIN_SPEECH) {	/* too short: retract */
			for (int i = FLAGS - 1 - v->run; i < FLAGS; i++) if (i >= 0) v->flags[i] = 0;
			v->sil = v->state = v->run = 0;
		} else {
			v->state = 3;
			v->flags[FLAGS - 1] = 0;
		}
		break;
	default:
		v->state = v->run = v->sil = 0;
		v->flags[FLAGS - 1] = 0;
		break;
	}
	memmove(v->last, v->last + 1, 9 * sizeof *v->last);
	v->last[9] = s;
}

int dnnvad_process(struct dnnvad *v, const int16_t *pcm, int n, int *flag, float *prob)
{
	int hops = 0;
	while (n > 0) {
		int take = DNNVAD_HOP - v->npend < n ? DNNVAD_HOP - v->npend : n;
		memcpy(v->pend + v->npend, pcm, take * sizeof *pcm);
		v->npend += take;
		pcm += take;
		n -= take;
		if (v->npend < DNNVAD_HOP) break;
		v->npend = 0;
		memmove(v->frame, v->frame + DNNVAD_HOP, DNNVAD_HOP * sizeof(float));
		for (int i = 0; i < DNNVAD_HOP; i++)	/* integer division, as stock */
			v->frame[DNNVAD_HOP + i] = (float)(int16_t)(v->pend[i] / 3) * (1.0f / 32768);
		v->prob = network(v);
		post(v, v->prob);
		hops++;
	}
	if (flag) *flag = v->flags[0];
	if (prob) *prob = v->prob;
	return hops;
}
