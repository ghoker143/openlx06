/* dsp.c against the definitions, aec.c against speexdsp */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <speex/speex_echo.h>
#include "aec.h"
#include "dsp.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); return 1; } } while (0)

static float noise(void) { return (float)rand() / (float)RAND_MAX * 2 - 1; }

static int test_fft(int n)
{
	static struct rfft f;
	float x[RFFT_MAX], re[RFFT_MAX / 2], im[RFFT_MAX / 2], y[RFFT_MAX];
	rfft_init(&f, n);
	for (int i = 0; i < n; i++) x[i] = noise();
	rfft(&f, x, re, im);
	for (int k = 0; k <= n / 2; k++) {
		double complex s = 0;
		for (int i = 0; i < n; i++) s += x[i] * cexp(-2 * M_PI * I * k * i / n);
		CHECK(fabs(creal(s) - (k < n / 2 ? re[k] : im[0])) < 1e-4);
		CHECK(k == 0 || k == n / 2 || fabs(cimag(s) - im[k]) < 1e-4);
	}
	rfft_inverse(&f, re, im, y);
	for (int i = 0; i < n; i++) CHECK(fabsf(y[i] / (float)n - x[i]) < 1e-5f);
	return 0;
}

static int test_affine(int in, int out)
{
	char *raw = malloc((size_t)(in + 1) * out * 4 + 1);
	float *w = malloc((size_t)(in + 1) * out * 4), *b = w + in * out, x[64], y[33];
	struct affine a;
	for (int i = 0; i < (in + 1) * out; i++) w[i] = noise();
	for (int i = 0; i < in; i++) x[i] = noise();
	memcpy(raw + 1, w, (size_t)(in + 1) * out * 4);		/* as in the model files */
	CHECK(!affine_init(&a, raw + 1, raw + 1 + in * out * 4, in, out));
	y[out] = 7;
	affine_run(&a, x, y);
	CHECK(y[out] == 7);
	for (int o = 0; o < out; o++) CHECK(fabsf(dot(w + o * in, x, in) + b[o] - y[o]) < 1e-5f);
	affine_free(&a);
	free(raw);
	free(w);
	return 0;
}

/* Playback with a different echo in each microphone, a talker in between: every sample as from speexdsp, but for
 * rounding */
static int test_aec(void)
{
	enum { BLOCKS = 900, L = 600 };
	static float ref[BLOCKS * AFE_BLOCK + L], ir[AFE_MICS][L];
	SpeexEchoState *st[AFE_MICS];
	struct aec *a = aec_new();
	int rate = AFE_RATE, worst = 0, differ = 0;
	double before = 0, after = 0;
	float lp = 0;
	CHECK(a);
	for (int m = 0; m < AFE_MICS; m++) {
		st[m] = speex_echo_state_init(AFE_BLOCK, 4096);
		speex_echo_ctl(st[m], SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
		for (int i = 0; i < L; i++) ir[m][i] = noise() * 0.1f * expf(-(float)i / 80);
	}
	for (int i = 0; i < BLOCKS * AFE_BLOCK; i++) ref[L + i] = 6000 * (lp = 0.9f * lp + 0.4f * noise());
	for (int b = 0; b < BLOCKS; b++) {
		int16_t mic[AFE_MICS][AFE_BLOCK], far[AFE_BLOCK], out[AFE_MICS][AFE_BLOCK], want[AFE_BLOCK];
		const float *r = ref + L + b * AFE_BLOCK;
		for (int n = 0; n < AFE_BLOCK; n++) {
			far[n] = (int16_t)fmaxf(fminf(r[n], 32767), -32768);
			float talker = b > 500 && b < 600 ? 3000 * sinf((float)(b * AFE_BLOCK + n) * 0.2f) * noise() : 0;
			for (int m = 0; m < AFE_MICS; m++) {
				float v = 10 * noise() + talker;
				for (int i = 0; i < L; i++) v += ir[m][i] * r[n - i];
				if (b == 700 && m == 2) v *= 20;	/* saturation */
				mic[m][n] = (int16_t)fmaxf(fminf(v, 32767), -32768);
			}
		}
		aec_run(a, mic, far, out);
		for (int m = 0; m < AFE_MICS; m++) {
			speex_echo_cancellation(st[m], mic[m], far, want);
			for (int n = 0; n < AFE_BLOCK; n++) {
				int d = abs(out[m][n] - want[n]);
				differ += d > 0;
				if (d > worst) worst = d;
				if (b >= 300 && b < 500) {
					before += (double)mic[m][n] * mic[m][n];
					after += (double)out[m][n] * out[m][n];
				}
			}
		}
	}
	double erle = 10 * log10(before / after);
	printf("aec: %d samples differ from speexdsp, by at most %d; echo %.0f dB down\n", differ, worst, erle);
	CHECK(worst <= 3 && differ < BLOCKS * AFE_BLOCK * AFE_MICS / 50);
	CHECK(erle > 20);
	for (int m = 0; m < AFE_MICS; m++) speex_echo_state_destroy(st[m]);
	aec_free(a);
	return 0;
}

int main(void)
{
	if (test_fft(256) || test_fft(512) || test_affine(40, 32) || test_affine(33, 10) || test_affine(64, 1) || test_aec())
		return 1;
	puts("test_dsp: OK");
	return 0;
}
