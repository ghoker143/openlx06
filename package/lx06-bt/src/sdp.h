/* SDP server (Bluetooth Core v5.3 Vol 3 Part B) for the speaker's few fixed records: A2DP Sink and, when
 * enabled, AVRCP Target/Controller. Pure request -> response; the L2CAP socket on PSM 1 lives in bt.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SDP_PSM 0x0001

/* records to publish (bit mask) */
#define SDP_REC_A2DP_SINK 1u
#define SDP_REC_AVRCP     2u	/* Target (category 2, absolute volume) + Controller (category 1) */
#define SDP_REC_AVRCP_CT  4u	/* the Controller alone */

void sdp_init(unsigned records);
/* One SDP PDU in, one out. mtu: the peer's receive MTU (the response never exceeds it).
 * Returns the response length (0: nothing to send). */
size_t sdp_handle(const uint8_t *req, size_t n, uint8_t *rsp, size_t cap, uint16_t mtu);
