/* AVRCP Controller: the speaker presses the phone's play/pause/next/previous and follows whether it plays.
 * Pure protocol (AVCTP single packets, AV/C); the L2CAP socket on PSM 23 lives in bt.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AVCTP_PSM 0x0017
#define AVRCP_MAX 64	/* no packet we send is longer */

enum { AVRCP_PLAY = 0x44, AVRCP_STOP = 0x45, AVRCP_PAUSE = 0x46, AVRCP_NEXT = 0x4B, AVRCP_PREVIOUS = 0x4C };
enum { AVRCP_UNKNOWN = -1, AVRCP_STOPPED, AVRCP_PLAYING, AVRCP_PAUSED };	/* or seeking (3, 4) */

struct avrcp {
	uint8_t label;
	int status;		/* what the phone says it is doing */
	int began;		/* event: it went from something else to playing; the caller resets it */
};

void avrcp_reset(struct avrcp *a);
/* ask to be told about the playback status (once connected); returns the packet length */
size_t avrcp_watch(struct avrcp *a, uint8_t *out);
/* a key, pressed (down = 1) and then released (0) */
size_t avrcp_key(struct avrcp *a, uint8_t key, int down, uint8_t *out);
/* one packet in, at most one out (0: none); out holds AVRCP_MAX */
size_t avrcp_packet(struct avrcp *a, const uint8_t *in, size_t n, uint8_t *out);
