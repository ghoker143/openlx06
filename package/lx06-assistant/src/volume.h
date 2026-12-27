/* The stock volume curve, shared by lx06-miot (which owns the volume) and lx06-assistant (fallback without it).
 *
 * The stock mediaplayer maps the percentage through player.cfg's volume_rate table (volume_step 3: index =
 * percent / 3 rounded to nearest, at least 1, 100 % = the last entry) onto an ALSA softvol "mysoftvol"
 * (0..255 = -51..0 dB, 0.2 dB per unit) in front of the amplifier, whose DSP scale the stock PPC3 blob leaves at
 * 0x009820d7 (+1.5 dB). Here the same gain goes onto the TAS5805M DSP scale itself ('SPK Master Playback
 * Volume', mainline table 0..158 in 1 dB steps, 110 = 0 dB), rounded down to whole dB (100 % = +1 dB);
 * 0 % writes 0 (-110 dB).
 */
#pragma once
#include <stdlib.h>

#define VOLUME_CTL "SPK Master Playback Volume"
#define VOLUME_RAW_0DB 110

static inline int volume_raw(int pct)
{
	/* /usr/share/mico/player.cfg volume_rate */
	static const unsigned char rate[] = { 0, 1, 25, 40, 55, 70, 85, 100, 110, 120, 125, 130, 135, 140, 145, 150,
					      155, 160, 165, 170, 175, 180, 185, 190, 195, 200, 205, 210, 215, 220, 225,
					      230, 235, 240, 245, 250, 255 };
	const int n = (int)sizeof rate, step = 3;
	if (pct <= 0) return 0;
	if (pct > 100) pct = 100;
	int i = pct / step;	/* the stock convert_volpercentto_rate */
	if (abs(pct - (i + 1) * step) <= pct % step) i++;
	if (i < 1) i = 1;
	if (i > n - 1 || pct >= 100) i = n - 1;
	int tenths = -510 + 2 * rate[i] + 15;	/* softvol dB + the blob's +1.5 dB, in tenths */
	int db = tenths >= 0 ? tenths / 10 : -((-tenths + 9) / 10);
	return VOLUME_RAW_0DB + db;
}

/* the percentage a raw value came from (the highest one giving it), 0 for mute */
static inline int volume_pct(int raw)
{
	if (raw <= 0) return 0;
	int best = 1;
	for (int p = 1; p <= 100; p++)
		if (volume_raw(p) <= raw) best = p;
	return best;
}
