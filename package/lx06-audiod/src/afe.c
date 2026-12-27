/* LX06 audio front end: see afe.h. */
#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "aec.h"
#include "afe.h"
#include "dsp.h"

#define N 256			/* STFT size */
#define H AFE_BLOCK		/* hop */
#define K (N / 2 + 1)		/* bins */
#define NANG 72			/* SRP azimuth grid: 5 degrees */
#define HALF_TURN (NANG / 2)
#define NPAIR (AFE_MICS * (AFE_MICS - 1) / 2)
#define SRP_K0 5		/* SRP band: 312 .. 4000 Hz */
#define SRP_K1 64
#define SRP_BINS (SRP_K1 - SRP_K0)
#define SRP_EVERY 4		/* blocks between SRP scans */
#define SOUND 343.0
#define VP_BLOCKS 120		/* voice power: window, 0.96 s */
#define VP_BINS 3		/* 2500, 3125 and 3750 Hz */
#define VP_HZ(b) (2500 + 625 * (b))
#define VP_SCALE (0.27 * 10000 / 32768 / 32768)	/* the stock psd_gain of the LX06 */

/* real and imaginary parts apart: see dsp.h */
struct spectrum { float re[K], im[K]; };

/* Mic positions (m) from the stock ParametersLoadDefault ("Lx06 position"): a 3.5 cm radius circle. */
static const double mic_pos[AFE_MICS][2] = {
	{ -0.0303, 0.0175 }, { 0, 0.035 }, { 0.0303, 0.0175 },
	{ 0.0303, -0.0175 }, { 0, -0.035 }, { -0.0303, -0.0175 },
};

struct agc {
	float gmax_db, target_db, level, gain, floor_db;
};

struct afe {
	struct afe_config cfg;
	struct aec *aec;

	struct rfft fft;
	float win[N];			/* sqrt-Hann: analysis and synthesis */
	float in_hist[AFE_MICS][H];
	float ola_wake[H], ola_asr[H];
	float ref_hist[H];
	struct spectrum X[AFE_MICS];

	/* DOA */
	int pi[NPAIR], pj[NPAIR];
	/* e^{+j w tau_m(theta)}; the other half of the circle has the conjugates */
	float steer_re[HALF_TURN][AFE_MICS][SRP_BINS], steer_im[HALF_TURN][AFE_MICS][SRP_BINS];
	float Rre[NPAIR][SRP_BINS], Rim[NPAIR][SRP_BINS];	/* smoothed PHAT cross-spectra */
	float energy_floor;
	int blocks, active_blocks;
	float doa, doa_conf;

	/* beamformer */
	double ginv[K][AFE_MICS][AFE_MICS];		/* (diffuse coherence + loading)^-1 per bin */
	struct spectrum w[AFE_MICS];
	float angle;
	int angle_votes, cand, hold;

	/* asr noise suppression */
	float S[K], Smin[K], Stmp[K], noise[K], gprev[K], pprev[K];

	/* residual echo suppression */
	float res_ref[K], leak[K], res_g[K];
	int near_end;			/* last block: the beam is well above the estimated residual echo */
	int ns_frames;
	float vad_snr;

	struct agc agc_wake, agc_asr;

	/* voice power */
	float vp_re[VP_BINS][H], vp_im[VP_BINS][H];	/* windowed DFT of one block */
	float complex vp[VP_BLOCKS][VP_BINS][AFE_MICS];	/* spectra of the last blocks */
	int vp_pos;
};

/* ---- STFT ---- */

static void stft(struct afe *a, float *hist, const float *in, struct spectrum *X)
{
	float buf[N];
	for (int n = 0; n < H; n++) {
		buf[n] = hist[n] * a->win[n];
		buf[H + n] = in[n] * a->win[H + n];
	}
	memcpy(hist, in, H * sizeof *hist);
	rfft(&a->fft, buf, X->re, X->im);
	X->re[K - 1] = X->im[0];
	X->im[0] = X->im[K - 1] = 0;
}

static void istft(struct afe *a, const struct spectrum *X, float *ola, float *out)
{
	float buf[N], im[K - 1];
	memcpy(im, X->im, sizeof im);
	im[0] = X->re[K - 1];
	rfft_inverse(&a->fft, X->re, im, buf);
	for (int n = 0; n < H; n++) {
		out[n] = ola[n] + buf[n] * (1.0f / N) * a->win[n];
		ola[n] = buf[H + n] * (1.0f / N) * a->win[H + n];
	}
}

/* ---- geometry ---- */

static double tau(int m, double az)	/* arrival time at mic m relative to the centre, seconds */
{
	return -(mic_pos[m][0] * cos(az) + mic_pos[m][1] * sin(az)) / SOUND;
}

static int invert6(double m[AFE_MICS][AFE_MICS], double inv[AFE_MICS][AFE_MICS])
{
	double t[AFE_MICS][2 * AFE_MICS];
	for (int i = 0; i < AFE_MICS; i++)
		for (int j = 0; j < 2 * AFE_MICS; j++) t[i][j] = j < AFE_MICS ? m[i][j] : (j - AFE_MICS == i);
	for (int c = 0; c < AFE_MICS; c++) {
		int p = c;
		for (int r = c + 1; r < AFE_MICS; r++) if (fabs(t[r][c]) > fabs(t[p][c])) p = r;
		if (fabs(t[p][c]) < 1e-12) return -1;
		for (int j = 0; j < 2 * AFE_MICS; j++) { double s = t[c][j]; t[c][j] = t[p][j]; t[p][j] = s; }
		double d = t[c][c];
		for (int j = 0; j < 2 * AFE_MICS; j++) t[c][j] /= d;
		for (int r = 0; r < AFE_MICS; r++) {
			if (r == c) continue;
			double f = t[r][c];
			for (int j = 0; j < 2 * AFE_MICS; j++) t[r][j] -= f * t[c][j];
		}
	}
	for (int i = 0; i < AFE_MICS; i++)
		for (int j = 0; j < AFE_MICS; j++) inv[i][j] = t[i][AFE_MICS + j];
	return 0;
}

/* Superdirective weights w = G^-1 d / (d^H G^-1 d), G = diffuse-field coherence + mu I. mu grows per bin
 * until the white-noise gain is acceptable (|w|^2 <= WNG_MAX): the 7 cm array is tiny compared with
 * low-frequency wavelengths. */
#define WNG_MAX 1.0

static void weights(int k, double az, float complex *w, double (*ginv)[AFE_MICS])
{
	double f = (double)k * AFE_RATE / N, om = 2 * M_PI * f;
	double complex d[AFE_MICS], g[AFE_MICS], den = 0;
	for (int m = 0; m < AFE_MICS; m++) d[m] = cexp(-I * om * tau(m, az));
	for (int i = 0; i < AFE_MICS; i++) {
		g[i] = 0;
		for (int j = 0; j < AFE_MICS; j++) g[i] += ginv[i][j] * d[j];
		den += conj(d[i]) * g[i];
	}
	for (int m = 0; m < AFE_MICS; m++) w[m] = (float complex)(g[m] / creal(den));
}

static void beam_init(struct afe *a)
{
	for (int k = 0; k < K; k++) {
		double f = (double)k * AFE_RATE / N, mu = 1e-3;
		for (;;) {
			double G[AFE_MICS][AFE_MICS];
			for (int i = 0; i < AFE_MICS; i++)
				for (int j = 0; j < AFE_MICS; j++) {
					double dx = mic_pos[i][0] - mic_pos[j][0], dy = mic_pos[i][1] - mic_pos[j][1];
					double x = 2 * M_PI * f * sqrt(dx * dx + dy * dy) / SOUND;
					G[i][j] = (x < 1e-9 ? 1 : sin(x) / x) + (i == j ? mu : 0);
				}
			invert6(G, a->ginv[k]);
			float complex w[AFE_MICS];
			double n2 = 0;
			weights(k, 0, w, a->ginv[k]);
			for (int m = 0; m < AFE_MICS; m++) n2 += crealf(w[m] * conjf(w[m]));
			if (n2 <= WNG_MAX || mu > 1e3) break;
			mu *= 1.5;
		}
	}
}

static void steer(struct afe *a, float deg)
{
	a->angle = deg;
	for (int k = 0; k < K; k++) {
		float complex w[AFE_MICS];
		weights(k, deg * M_PI / 180, w, a->ginv[k]);
		for (int m = 0; m < AFE_MICS; m++) { a->w[m].re[k] = crealf(w[m]); a->w[m].im[k] = cimagf(w[m]); }
	}
}

static void doa_init(struct afe *a)
{
	int p = 0;
	for (int i = 0; i < AFE_MICS; i++)
		for (int j = i + 1; j < AFE_MICS; j++) { a->pi[p] = i; a->pj[p] = j; p++; }
	for (int t = 0; t < HALF_TURN; t++)
		for (int m = 0; m < AFE_MICS; m++)
			for (int k = SRP_K0; k < SRP_K1; k++) {
				double ph = 2 * M_PI * k * AFE_RATE / N * tau(m, t * 2 * M_PI / NANG);
				a->steer_re[t][m][k - SRP_K0] = (float)cos(ph);
				a->steer_im[t][m][k - SRP_K0] = (float)sin(ph);
			}
	a->doa = -1;
}

/* Accumulate PHAT cross-spectra on active frames; every SRP_EVERY blocks scan the azimuth grid. The
 * steering angle follows the estimate after it is seen on 3 consecutive confident scans. */
static void doa_update(struct afe *a, int active)
{
	if (active) {
		const float al = 0.9f;
		for (int p = 0; p < NPAIR; p++) {
			const struct spectrum *X = &a->X[a->pi[p]], *Y = &a->X[a->pj[p]];
			float *Rr = a->Rre[p], *Ri = a->Rim[p];
#pragma GCC ivdep
			for (int k = 0; k < SRP_BINS; k++) {
				float xr = X->re[k + SRP_K0], xi = X->im[k + SRP_K0];
				float yr = Y->re[k + SRP_K0], yi = Y->im[k + SRP_K0];
				float cr = xr * yr + xi * yi, ci = xi * yr - xr * yi;
				float g = (1 - al) / fmaxf(sqrtf(cr * cr + ci * ci), 1e-9f);
				Rr[k] = al * Rr[k] + g * cr;
				Ri[k] = al * Ri[k] + g * ci;
			}
		}
		a->active_blocks++;
	}
	if (++a->blocks % SRP_EVERY || a->active_blocks < SRP_EVERY) return;
	a->active_blocks = 0;

	float srp[NANG], best = -1e30f, mean = 0, var = 0;
	int bt = 0;
	for (int t = 0; t < HALF_TURN; t++) {
		float s = 0, c = 0;	/* Re(R e_i e_j*) = s - c, half a turn further s + c */
		for (int p = 0; p < NPAIR; p++) {
			const float *ir = a->steer_re[t][a->pi[p]], *ii = a->steer_im[t][a->pi[p]];
			const float *jr = a->steer_re[t][a->pj[p]], *ji = a->steer_im[t][a->pj[p]];
			float er[SRP_BINS], ei[SRP_BINS];
			for (int k = 0; k < SRP_BINS; k++) {
				er[k] = ir[k] * jr[k] + ii[k] * ji[k];
				ei[k] = ii[k] * jr[k] - ir[k] * ji[k];
			}
			s += dot(a->Rre[p], er, SRP_BINS);
			c += dot(a->Rim[p], ei, SRP_BINS);
		}
		srp[t] = s - c;
		srp[t + HALF_TURN] = s + c;
	}
	for (int t = 0; t < NANG; t++) {
		mean += srp[t];
		if (srp[t] > best) { best = srp[t]; bt = t; }
	}
	mean /= NANG;
	for (int t = 0; t < NANG; t++) var += (srp[t] - mean) * (srp[t] - mean);
	a->doa_conf = (best - mean) / sqrtf(var / NANG + 1e-9f);
	a->doa = bt * 360.0f / NANG;
	if (a->hold || a->cfg.fixed_angle >= 0 || a->doa_conf < 2.0f) return;
	float diff = fabsf(a->doa - a->angle);
	if (diff > 180) diff = 360 - diff;
	if (diff <= 360.0f / NANG) { a->angle_votes = 0; return; }
	if (bt == a->cand) {
		if (++a->angle_votes >= 3) { steer(a, a->doa); a->angle_votes = 0; }
	} else {
		a->cand = bt;
		a->angle_votes = 1;
	}
}

/* ---- residual echo suppression ----
 * What the linear AEC leaves is mostly non-linear and late echo. Model its power in each bin as
 * leak(k) * a decaying peak-hold of the reference power, with leak(k) tracked from below (falls fast,
 * rises ~5 dB/s; near-end speech only raises the ratio), and subtract it with over-estimation. */

#define RES_DECAY 0.85f		/* reference peak-hold decay per block (~90 dB/s): the reverberation tail */
#define RES_OVER 16.0f		/* over-estimation of the echo power: leak(k) tracks a minimum */

static void res_run(struct afe *a, struct spectrum *Y, const struct spectrum *R, int echo, float floor)
{
	float ey = 0, ee = 0;
	for (int k = 0; k < K; k++) {
		float pr = R->re[k] * R->re[k] + R->im[k] * R->im[k], py = Y->re[k] * Y->re[k] + Y->im[k] * Y->im[k];
		a->res_ref[k] = fmaxf(pr, RES_DECAY * a->res_ref[k]);
		if (echo && a->res_ref[k] > 1.0f) {
			float r = py / a->res_ref[k];
			if (a->leak[k] <= 0) a->leak[k] = r;
			else a->leak[k] = r < a->leak[k] ? 0.7f * a->leak[k] + 0.3f * r : a->leak[k] * 1.01f;
		}
		float e = RES_OVER * a->leak[k] * a->res_ref[k];
		if (k >= SRP_K0 && k < SRP_K1) { ey += py; ee += e; }
		float g = py > 0 ? fmaxf(1 - e / py, floor) : floor;
		a->res_g[k] = g < a->res_g[k] ? g : 0.5f * a->res_g[k] + 0.5f * g;	/* fast attack, ~16 ms release */
		Y->re[k] *= a->res_g[k];
		Y->im[k] *= a->res_g[k];
	}
	a->near_end = ey > 4 * ee;
}

/* ---- noise suppression (minimum statistics + decision-directed Wiener) ---- */

#define NS_WIN 96		/* minimum search sub-window, blocks (0.77 s) */
#define VAD_SNR 4.0f		/* speech: band energy 6 dB over the noise estimate */

static int ns(struct afe *a, struct spectrum *Y)
{
	float gmin = powf(10, a->cfg.ns_floor_db / 20), e_sig = 0, e_noise = 0;
	int first = a->ns_frames == 0;
	for (int k = 0; k < K; k++) {
		float P = Y->re[k] * Y->re[k] + Y->im[k] * Y->im[k];
		if (first) { a->S[k] = a->Smin[k] = a->Stmp[k] = a->noise[k] = P + 1e-6f; a->pprev[k] = P; a->gprev[k] = 1; }
		a->S[k] = 0.85f * a->S[k] + 0.15f * P;
		a->Smin[k] = fminf(a->Smin[k], a->S[k]);
		a->Stmp[k] = fminf(a->Stmp[k], a->S[k]);
		if (a->ns_frames % NS_WIN == NS_WIN - 1) { a->Smin[k] = fminf(a->Stmp[k], a->S[k]); a->Stmp[k] = a->S[k]; }
		float nk = 1.5f * a->Smin[k] + 1e-6f;	/* minimum-statistics bias */
		a->noise[k] = 0.9f * a->noise[k] + 0.1f * nk;
		float post = P / a->noise[k];
		float prio = 0.98f * a->gprev[k] * a->gprev[k] * a->pprev[k] / a->noise[k] +
			     0.02f * fmaxf(post - 1, 0);
		float g = fmaxf(prio / (1 + prio), gmin);
		a->gprev[k] = g;
		a->pprev[k] = P;
		Y->re[k] *= g;
		Y->im[k] *= g;
		if (k >= SRP_K0 && k < SRP_K1) { e_sig += P; e_noise += a->noise[k]; }
	}
	a->ns_frames++;
	a->vad_snr = e_sig / e_noise;
	return a->ns_frames > 20 && a->vad_snr > VAD_SNR;
}

/* ---- AGC: peak-envelope compressor (fixed digital mode of the stock WebRTC AGC) ---- */

#define AGC_SUB 16		/* 1 ms */
#define AGC_KNEE 8.0f

static float agc_gain_db(const struct agc *g, float lvl_db)
{
	float x = lvl_db - (g->target_db - g->gmax_db);	/* > 0: above the compression threshold */
	if (x <= -AGC_KNEE / 2) return g->gmax_db;
	if (x >= AGC_KNEE / 2) return g->target_db - lvl_db;
	x += AGC_KNEE / 2;
	return g->gmax_db - x * x / (2 * AGC_KNEE);
}

/* Like the WebRTC digital AGC, do not lift the background: the gain fades out for levels within
 * AGC_GATE dB of the tracked noise floor. */
#define AGC_GATE 12.0f

static void agc_run(struct agc *g, const float *in, int16_t *out)
{
	const float rel = expf(-1.0f / 150);	/* level release: 150 ms per 1 ms step */
	for (int s = 0; s < H; s += AGC_SUB) {
		float pk = 1;
		for (int n = 0; n < AGC_SUB; n++) pk = fmaxf(pk, fabsf(in[s + n]));
		g->level = pk > g->level ? pk : rel * g->level + (1 - rel) * pk;
		float lvl = 20 * log10f(g->level / 32768);
		g->floor_db = lvl < g->floor_db ? lvl : g->floor_db + 0.004f;	/* rises 4 dB/s */
		if (g->floor_db < -80) g->floor_db = -80;
		float open = fminf(fmaxf((lvl - g->floor_db - 3) / (AGC_GATE - 3), 0), 1);
		float target = powf(10, open * agc_gain_db(g, lvl) / 20);
		/* the gain may jump down at once (attack) but rises over ~10 ms */
		float g1 = target < g->gain ? target : g->gain + (target - g->gain) * 0.1f;
		for (int n = 0; n < AGC_SUB; n++) {
			float gg = g->gain + (g1 - g->gain) * (n + 1) / AGC_SUB;
			float v = in[s + n] * gg;
			out[s + n] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
		}
		g->gain = g1;
	}
}

/* ---- voice power ----
 * As in the stock library (libmdspeech, decision algorithm v17): in each 8 ms block the cross-spectra of the mics
 * are modelled as one plane wave plus diffuse noise, R = S d d^H + N sinc, and solved for S by least squares; |S|
 * is summed over three bins and averaged. Stock takes the direction of each block from an SRP scan, here it is the
 * one that fits the whole window best. On recordings the two agree within about 1 dB. */

static void vp_init(struct afe *a)
{
	for (int b = 0; b < VP_BINS; b++)
		for (int n = 0; n < H; n++) {
			double w = 0.5 - 0.5 * cos(2 * M_PI * n / (H - 1)), ph = 2 * M_PI * VP_HZ(b) * n / AFE_RATE;
			a->vp_re[b][n] = (float)(w * cos(ph));
			a->vp_im[b][n] = (float)(w * -sin(ph));
		}
}

static void vp_block(struct afe *a, int m, const float *x)
{
	for (int b = 0; b < VP_BINS; b++)
		a->vp[a->vp_pos][b][m] = dot(x, a->vp_re[b], H) + dot(x, a->vp_im[b], H) * I;
}

/* Least squares for one bin: dr, nr = the cross-spectra projected on the plane wave and on the noise. Returns S;
 * *fit is the energy the model explains. */
struct vp_dir { float c[NPAIR], s[NPAIR], dn; };

static float vp_solve(const struct vp_dir *d, const float *g, float nn, const float complex *r, float diag, float *fit)
{
	const float dd = AFE_MICS * AFE_MICS;
	float dr = diag, nr = diag;
	for (int p = 0; p < NPAIR; p++) {
		dr += 2 * (crealf(r[p]) * d->c[p] + cimagf(r[p]) * d->s[p]);
		nr += 2 * crealf(r[p]) * g[p];
	}
	float det = dd * nn - d->dn * d->dn, S = (dr * nn - nr * d->dn) / det, D = (nr * dd - dr * d->dn) / det;
	*fit = S * dr + D * nr;
	return S;
}

float afe_voice_power(const struct afe *a)
{
	float complex r[VP_BLOCKS][VP_BINS][NPAIR], total[VP_BINS][NPAIR] = { 0 };
	float diag[VP_BLOCKS][VP_BINS] = { 0 }, dtotal[VP_BINS] = { 0 }, g[VP_BINS][NPAIR], nn[VP_BINS], best = 0, fit;
	struct vp_dir dir[VP_BINS] = { 0 };

	for (int t = 0; t < VP_BLOCKS; t++)
		for (int b = 0; b < VP_BINS; b++) {
			const float complex *X = a->vp[t][b];
			for (int m = 0; m < AFE_MICS; m++) diag[t][b] += crealf(X[m] * conjf(X[m]));
			dtotal[b] += diag[t][b];
			for (int p = 0; p < NPAIR; p++) total[b][p] += r[t][b][p] = X[a->pi[p]] * conjf(X[a->pj[p]]);
		}
	for (int b = 0; b < VP_BINS; b++) {
		nn[b] = AFE_MICS;
		for (int p = 0; p < NPAIR; p++) {
			const double *i = mic_pos[a->pi[p]], *j = mic_pos[a->pj[p]];
			double x = 2 * M_PI * VP_HZ(b) / SOUND * hypot(i[0] - j[0], i[1] - j[1]);
			g[b][p] = (float)(sin(x) / x);
			nn[b] += 2 * g[b][p] * g[b][p];
		}
	}
	for (int n = 0; n < 36 * 4; n++) {	/* azimuth in steps of 10, elevation 0, 15, 30 and 45 degrees */
		double az = n % 36 * M_PI / 18, el = n / 36 * M_PI / 12;
		struct vp_dir d[VP_BINS];
		float sum = 0;
		for (int b = 0; b < VP_BINS; b++) {
			d[b].dn = AFE_MICS;
			for (int p = 0; p < NPAIR; p++) {
				float ph = (float)(-2 * M_PI * VP_HZ(b) * cos(el) * (tau(a->pi[p], az) - tau(a->pj[p], az)));
				d[b].c[p] = cosf(ph);
				d[b].s[p] = sinf(ph);
				d[b].dn += 2 * d[b].c[p] * g[b][p];
			}
			vp_solve(&d[b], g[b], nn[b], total[b], dtotal[b], &fit);
			sum += fit;
		}
		if (sum > best) { best = sum; memcpy(dir, d, sizeof dir); }
	}
	if (best <= 0) return 0;
	float power = 0;
	for (int t = 0; t < VP_BLOCKS; t++)
		for (int b = 0; b < VP_BINS; b++)
			power += fabsf(vp_solve(&dir[b], g[b], nn[b], r[t][b], diag[t][b], &fit));
	return power * (float)(VP_SCALE / VP_BLOCKS);
}

/* ---- top level ---- */

void afe_default_config(struct afe_config *c)
{
	*c = (struct afe_config){
		.aec = 1, .post_gain = 4,
		.wake_gain_db = 20, .asr_gain_db = 28, .target_dbfs = -3, .ns_floor_db = -12, .res_floor_db = -20,
		.fixed_angle = -1,
	};
}

struct afe *afe_new(const struct afe_config *c)
{
	struct afe *a = calloc(1, sizeof *a);
	if (!a) return NULL;
	a->cfg = *c;
	if (c->aec && !(a->aec = aec_new())) { free(a); return NULL; }
	rfft_init(&a->fft, N);
	for (int n = 0; n < N; n++) a->win[n] = sinf((float)M_PI * n / N);
	doa_init(a);
	beam_init(a);
	vp_init(a);
	steer(a, c->fixed_angle >= 0 ? (float)c->fixed_angle : 0);
	a->agc_wake = (struct agc){ c->wake_gain_db, c->target_dbfs, 1, 1, 0 };
	a->agc_asr = (struct agc){ c->asr_gain_db, c->target_dbfs, 1, 1, 0 };
	a->energy_floor = 1e30f;
	for (int k = 0; k < K; k++) a->res_g[k] = 1;
	return a;
}

void afe_free(struct afe *a)
{
	if (!a) return;
	aec_free(a->aec);
	free(a);
}

void afe_hold(struct afe *a, int hold)
{
	a->hold = hold;
}

void afe_process(struct afe *a, const int16_t mic[AFE_MICS][AFE_BLOCK], const int16_t *ref,
		 int16_t *wake, int16_t *asr, struct afe_result *res)
{
	int echo = 0;
	int16_t clean[AFE_MICS][H];
	if (ref && a->cfg.aec)
		for (int n = 0; n < H && !echo; n++) echo = ref[n] >= 10 || ref[n] <= -10;

	/* 1. echo cancellation per mic (stock: bypassed while the reference is silent). Stock also runs a
	 * Speex preprocessor here, but with denoise disabled, so it leaves the signal alone; speexdsp's
	 * residual echo suppression would distort near-end speech (talker correlation 0.98 -> 0.71). */
	if (echo) aec_run(a->aec, mic, ref, clean);
	float energy = 0;
	for (int m = 0; m < AFE_MICS; m++) {
		const int16_t *src = echo ? clean[m] : mic[m];
		const struct spectrum *X = &a->X[m];
		float x[H];
		for (int n = 0; n < H; n++) x[n] = src[n];
		vp_block(a, m, x);
		for (int n = 0; n < H; n++) x[n] *= a->cfg.post_gain;
		stft(a, a->in_hist[m], x, &a->X[m]);
		energy += dot(X->re + SRP_K0, X->re + SRP_K0, SRP_BINS) + dot(X->im + SRP_K0, X->im + SRP_K0, SRP_BINS);
	}

	a->vp_pos = (a->vp_pos + 1) % VP_BLOCKS;

	/* 2. direction of arrival on frames clearly above the noise floor; during playback only where the
	 * beam was well above the estimated residual echo, which would pull the beam towards the speaker */
	a->energy_floor = energy < a->energy_floor ? energy : a->energy_floor * 1.003f;
	doa_update(a, energy > 4 * a->energy_floor && (!echo || a->near_end));

	/* 3. beam, 4. residual echo suppression, 5. wake stream, 6. asr stream */
	struct spectrum Y = { 0 }, R;
	float out[H];
	for (int m = 0; m < AFE_MICS; m++) {
		const struct spectrum *w = &a->w[m], *X = &a->X[m];
		for (int k = 0; k < K; k++) {
			Y.re[k] += w->re[k] * X->re[k] + w->im[k] * X->im[k];
			Y.im[k] += w->re[k] * X->im[k] - w->im[k] * X->re[k];
		}
	}
	for (int k = 0; k < 2; k++) Y.re[k] = Y.im[k] = 0;	/* < 94 Hz: rumble, and the beam has no directivity */
	if (a->cfg.aec && a->cfg.res_floor_db < 0) {
		for (int n = 0; n < H; n++) out[n] = ref ? ref[n] * a->cfg.post_gain : 0;
		stft(a, a->ref_hist, out, &R);
		res_run(a, &Y, &R, echo, powf(10, a->cfg.res_floor_db / 20));
	}
	istft(a, &Y, a->ola_wake, out);
	agc_run(&a->agc_wake, out, wake);
	int vad = ns(a, &Y);
	istft(a, &Y, a->ola_asr, out);
	agc_run(&a->agc_asr, out, asr);

	if (res) {
		res->angle = a->angle;
		res->doa = a->doa_conf >= 2.0f ? a->doa : -1;
		res->vad = vad;
		res->echo = echo;
	}
}
