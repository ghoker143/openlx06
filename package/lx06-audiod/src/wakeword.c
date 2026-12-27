/* lx06-wakeword: run the Rice-compatible wake-word engine over an audio stream, one line per event.
 *
 *   lx06-wakeword [-g gain] kws-l1.bin kws-l2.bin [in|-]          16 kHz mono s16le
 *   lx06-wakeword -m [-g gain] kws-l1.bin kws-l2.bin [in|-]       hw:0,1 capture: 48 kHz, 8 ch S32_LE
 *                                                                (mics 0-5 averaged, 48k -> 16k)
 * e.g. arecord -D hw:0,1 -c 8 -r 48000 -f S32_LE -t raw | lx06-wakeword -m kws-l1.bin kws-l2.bin
 * The gain (default 1 for s16 input, 4 for -m: stock xaudio shifts its 16-bit capture left by 2) is applied
 * before the engine.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rice.h"

#define MICS 6
#define CH 8
#define TAPS 96		/* 48k -> 16k anti-alias low-pass, cut-off 7.2 kHz */

static float fir[TAPS];

static void fir_init(void)
{
	double fc = 7200.0 / 48000.0, sum = 0;
	for (int i = 0; i < TAPS; i++) {
		double n = i - (TAPS - 1) / 2.0;
		double sinc = n == 0 ? 2 * fc : sin(2 * M_PI * fc * n) / (M_PI * n);
		double w = 0.42 - 0.5 * cos(2 * M_PI * i / (TAPS - 1)) + 0.08 * cos(4 * M_PI * i / (TAPS - 1));
		fir[i] = (float)(sinc * w);
		sum += fir[i];
	}
	for (int i = 0; i < TAPS; i++) fir[i] /= (float)sum;
}

static int16_t clip16(float v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v); }

int main(int argc, char **argv)
{
	struct rice *r;
	FILE *in = stdin;
	int16_t pcm[RICE_FRAME_SAMPLES];
	struct rice_event ev;
	int multi = 0, opt;
	float gain = 0, hist[TAPS] = { 0 }, dc_x = 0, dc_y = 0;
	long frames = 0;

	while ((opt = getopt(argc, argv, "mg:")) != -1) {
		if (opt == 'm') multi = 1;
		else if (opt == 'g') gain = strtof(optarg, NULL);
		else goto usage;
	}
	if (argc - optind < 2) {
usage:
		fprintf(stderr, "usage: %s [-m] [-g gain] kws-l1.bin kws-l2.bin [in|-]\n", argv[0]);
		return 2;
	}
	if (!gain) gain = multi ? 4 : 1;
	r = rice_new(argv[optind], argv[optind + 1]);
	if (!r) return 1;
	if (argc - optind > 2 && strcmp(argv[optind + 2], "-") && !(in = fopen(argv[optind + 2], "rb"))) {
		perror(argv[optind + 2]);
		return 1;
	}
	fprintf(stderr, "models: %s, %s\n", rice_version(r, 0), rice_version(r, 1));
	setvbuf(stdout, NULL, _IOLBF, 0);
	fir_init();
	for (;;) {
		if (multi) {
			int32_t raw[3 * RICE_FRAME_SAMPLES][CH];
			if (fread(raw, sizeof raw, 1, in) != 1) break;
			for (int i = 0; i < 3 * RICE_FRAME_SAMPLES; i++) {
				float x = 0, y;
				for (int c = 0; c < MICS; c++) x += (float)(raw[i][c] >> 16);
				x *= 1.0f / MICS;
				y = x - dc_x + 0.999f * dc_y;	/* DC blocker */
				dc_x = x; dc_y = y;
				memmove(hist, hist + 1, (TAPS - 1) * sizeof *hist);
				hist[TAPS - 1] = y;
				if (i % 3 == 2) {
					float s = 0;
					for (int k = 0; k < TAPS; k++) s += fir[k] * hist[k];
					pcm[i / 3] = clip16(s * gain);
				}
			}
		} else {
			if (fread(pcm, sizeof pcm[0], RICE_FRAME_SAMPLES, in) != RICE_FRAME_SAMPLES) break;
			if (gain != 1)
				for (int i = 0; i < RICE_FRAME_SAMPLES; i++) pcm[i] = clip16(pcm[i] * gain);
		}
		frames++;
		if (rice_process(r, pcm, &ev))
			printf("%s start=%lld end=%lld score=%.6f t=%.2fs\n", ev.type == RICE_WAKEUP ? "wakeup" : "suspect",
			       (long long)ev.start_frame, (long long)ev.end_frame, ev.score, frames / 100.0);
	}
	rice_free(r);
	return 0;
}
