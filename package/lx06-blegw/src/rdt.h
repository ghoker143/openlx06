/* Mi reliable data transfer (stock "rdt", mibt_mesh_rtl) over the FE95 secure-auth characteristic (0x0016).
 *
 * Every frame starts with a 16-bit little-endian sequence number. Frames with SN 0 are control frames
 * [00 00][mode][...]:
 *   mode 0  segmented command   [type][frame count u16]
 *   mode 1  segmented ack       [status]: 0 success, 1 ready, 5 lost + the missing SNs (u16 each)
 *   mode 2  single packet       [type][data] (payloads shorter than one data frame minus one byte)
 *   mode 3  single packet ack   [status] (0 success)
 *   mode 4/5 MTU management     (only above the default 23-byte ATT MTU; not used here)
 * Data frames carry SN 1..count with a fixed chunk (MTU - 3 - 2 = 18 bytes at MTU 23); the last one is shorter.
 * The sender waits for "ready" after the command and for "success" (or a lost list to resend) after the data;
 * the receiver acks "ready" on the command, "success" once every frame arrived. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RDT_CHUNK 18
#define RDT_MAX 1024

enum { RDT_IDLE, RDT_RECV_CMD, RDT_RECV_DATA, RDT_SEND_SINGLE, RDT_SEND_READY, RDT_SEND_DONE, RDT_OK, RDT_FAILED };

struct rdt {
	int state;
	uint8_t type;		/* received or sent payload type */
	uint8_t buf[RDT_MAX];
	size_t len, cap;
	unsigned frames, received;
	uint8_t got[(RDT_MAX + RDT_CHUNK - 1) / RDT_CHUNK];
	long long deadline, last_rx;
	int lost_rounds;
	/* write one frame to the peer; 0 or -1 */
	int (*send)(void *ctx, const uint8_t *frame, size_t len);
	void *ctx;
};

/* wait for one payload of at most cap bytes */
void rdt_recv(struct rdt *r, size_t cap, long long now);
/* send one payload; 0 or -1 */
int rdt_send(struct rdt *r, uint8_t type, const uint8_t *data, size_t len, long long now);
/* a notification of the characteristic: returns 1 when the transfer finished (RDT_OK), -1 when it failed */
int rdt_input(struct rdt *r, const uint8_t *p, size_t n, long long now);
/* timers: -1 when the transfer failed, else ms until it needs to run again (or a large value when idle) */
int rdt_tick(struct rdt *r, long long now);
