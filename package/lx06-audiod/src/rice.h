/* Wake-word engine compatible with the stock "Rice" models.
 *
 * Input: 16 kHz mono s16 audio. Two models in cascade, as the stock libxaudio_engine.so does:
 *   L1 runs continuously (Kaldi MFCC -> TDNN -> token-passing Viterbi over the keyword graph);
 *   when it fires, L2 (a bigger TDNN, same graph) re-decodes the buffered features from shortly
 *   before the keyword and keeps following the live stream. L2 firing within RICE_CONFIRM_FRAMES
 *   of L1 is a real wakeup; otherwise the L1 hit is reported as a suspect wakeup when that window
 *   closes: not a wake-up (stock only uploads some as samples).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RICE_FRAME_SAMPLES 160 /* 10 ms */

enum rice_event_type { RICE_NONE = 0, RICE_WAKEUP = 1, RICE_SUSPECT = 2 };

struct rice_event {
	enum rice_event_type type;
	int64_t start_frame;	/* keyword span in 10 ms frames since rice_new() or rice_reset() */
	int64_t end_frame;
	float score;		/* filler-path cost minus best-path cost at detection (larger: clearer) */
};

struct rice;

/* l1/l2: model containers as extracted by tools/extract-wakeup.py. Returns NULL (and prints why) on error. */
struct rice *rice_new(const char *l1_path, const char *l2_path);
/* Discard the partial keyword and restart frame numbering without reloading the models. */
void rice_reset(struct rice *r);
void rice_free(struct rice *r);
/* Feed one 10 ms frame (RICE_FRAME_SAMPLES samples). Returns 1 and fills *ev when an event fires. */
int rice_process(struct rice *r, const int16_t *pcm, struct rice_event *ev);
/* Model version strings, e.g. "kws_s12a_1.1.7_0_level1". */
const char *rice_version(const struct rice *r, int level);
