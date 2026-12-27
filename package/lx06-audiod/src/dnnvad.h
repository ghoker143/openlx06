/* Reimplementation of the stock xaudio DNN VAD (DnnVadProcessPostAgc / DnnVadProcess):
 *   256-sample hops (16 ms) of the 16 kHz asr stream, samples / 3
 *   -> 512-point frame, symmetric Hamming window, |FFT| of 257 bins (bins 249-256 x 1e-5)
 *   -> 7 frames stacked -> dense 1799-64-64-64-1 (ReLU, sigmoid) = speech probability
 *   -> adaptive-threshold state machine (8-hop hangover, 5-hop minimum), decisions delayed by 9 hops.
 * Weights: vad.bin from tools/extract-wakeup.py.
 */
#pragma once
#include <stdint.h>

#define DNNVAD_HOP 256

struct dnnvad;

struct dnnvad *dnnvad_new(const char *vad_bin);
void dnnvad_free(struct dnnvad *v);
/* Feed any number of samples. Returns the number of hops completed; *flag is the latest (delayed)
 * speech decision and *prob the latest network output. */
int dnnvad_process(struct dnnvad *v, const int16_t *pcm, int n, int *flag, float *prob);
