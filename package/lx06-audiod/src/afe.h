/* Audio front end for the LX06 6-mic array, the counterpart of the stock
 * xaudio AEC + AFE stages:
 *   per mic: echo canceller (aec.h, 256 ms tail)
 *   -> STFT (256-point, hop 128) -> SRP-PHAT direction of arrival -> superdirective MVDR beam
 *   -> residual echo suppression (reference-driven)
 *   -> wake stream: beam -> AGC (+20 dB, -3 dBFS)
 *   -> asr stream:  beam -> noise suppression -> AGC (+28 dB, -3 dBFS)
 * All audio is 16 kHz int16; one call processes one 128-sample block (8 ms).
 */
#pragma once
#include <stdint.h>

#define AFE_MICS 6
#define AFE_BLOCK 128
#define AFE_RATE 16000

struct afe_config {
	int aec;		/* run the echo canceller (needs the reference channel) */
	float post_gain;	/* gain after AEC, before the beamformer (stock: << 2) */
	float wake_gain_db;	/* AGC compression gain of the wake stream (stock 20) */
	float asr_gain_db;	/* ... of the asr stream (stock 28) */
	float target_dbfs;	/* AGC output target (stock -3) */
	float ns_floor_db;	/* asr noise suppression gain floor */
	float res_floor_db;	/* residual echo suppression gain floor (0: off) */
	int fixed_angle;	/* >= 0: steer the beam to this azimuth (degrees) instead of tracking */
};

struct afe_result {
	float angle;		/* steering azimuth, degrees [0, 360) in the mic coordinate frame */
	float doa;		/* latest raw SRP-PHAT estimate, or -1 */
	int vad;		/* speech present in the asr stream */
	int echo;		/* reference active (AEC running) */
};

struct afe;

void afe_default_config(struct afe_config *c);
struct afe *afe_new(const struct afe_config *c);
void afe_free(struct afe *a);
/* mic: AFE_MICS planar blocks; ref: the playback reference (may be NULL). Writes AFE_BLOCK samples
 * to wake[] and asr[] (output delay: one block). */
void afe_process(struct afe *a, const int16_t mic[AFE_MICS][AFE_BLOCK], const int16_t *ref,
		 int16_t *wake, int16_t *asr, struct afe_result *res);
/* Freeze the steering angle (e.g. from wake-up until the end of the utterance). */
void afe_hold(struct afe *a, int hold);
/* Voice power over the last 0.96 s (about the wake word): the level of the talker's direct sound, without the
 * room's diffuse sound, on the scale of the stock mdspeech library. Xiaomi speakers in earshot of each other
 * compare it to find the one closest to the talker. */
float afe_voice_power(const struct afe *a);
