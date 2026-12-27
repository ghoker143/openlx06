/* Kernels shared by the echo canceller, the front end and the two neural networks. Plain C and GCC vector types:
 * NEON on the speaker, SSE in the host tests.
 *
 * The Cortex-A53 runs in order, a multiply-add takes 4 cycles and a miss of the 512 KB L2 cache is expensive: sums
 * are kept in several registers, and spectra have separate real and imaginary parts, which need no shuffling.
 */
#pragma once

typedef float v4f __attribute__((vector_size(16)));
typedef v4f v4f_mem __attribute__((aligned(4), may_alias));	/* only for access: GCC 15 cannot pass it to functions */
static inline v4f v4_load(const float *p) { return *(const v4f_mem *)p; }
typedef int v4i __attribute__((vector_size(16)));
typedef v4i v4i_mem __attribute__((aligned(4), may_alias));
static inline v4f v4_from_int(const int *p) { return __builtin_convertvector(*(const v4i_mem *)p, v4f); }
static inline float v4_sum(v4f v) { return (v[0] + v[1]) + (v[2] + v[3]); }

float dot(const float *a, const float *b, int n);
/* y = W x + b, a layer of a network. The weights do not fit the caches: they are stored in the order of use (the
 * columns of 8 rows at a time), so that memory is read as a single stream. */
struct affine { int in, out; float *w; };
int affine_init(struct affine *a, const void *w, const void *b, int in, int out);	/* w[out][in], of any alignment */
void affine_free(struct affine *a);
void affine_run(const struct affine *a, const float *x, float *y);

/* FFT of n = 256 or 512 real samples. Spectra are n / 2 bins; im[0], which would be 0, holds the bin at half the
 * sampling rate. Neither direction scales: rfft_inverse(rfft(x)) = n x. */
#define RFFT_MAX 512
struct rfft {
	int n;
	float twr[RFFT_MAX / 2], twi[RFFT_MAX / 2];		/* e^{-2 pi i k / n} */
	float w[3][2][RFFT_MAX];				/* of the radix-4 passes, one after the other */
};
void rfft_init(struct rfft *f, int n);
void rfft(const struct rfft *f, const float *x, float *re, float *im);
void rfft_inverse(const struct rfft *f, const float *re, const float *im, float *x);
