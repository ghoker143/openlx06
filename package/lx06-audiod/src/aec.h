/* Echo canceller for several microphones that hear the same loudspeaker: see aec.c. */
#pragma once
#include <stdint.h>
#include "afe.h"

struct aec;

struct aec *aec_new(void);
void aec_free(struct aec *a);
/* one block of 16 kHz samples; ref is what the loudspeaker plays */
void aec_run(struct aec *a, const int16_t mic[AFE_MICS][AFE_BLOCK], const int16_t ref[AFE_BLOCK],
	     int16_t out[AFE_MICS][AFE_BLOCK]);
