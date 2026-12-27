/* Bluetooth Mesh PB-ADV, provisioner side. All times are monotonic ms.
 * Only the Mesh TX scheduler touches the controller. */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum pb_state { PB_IDLE, PB_OPENING, PB_OPEN, PB_CLOSING, PB_DONE };
struct pb_link {
	enum pb_state state;
	uint8_t link[4], uuid[16], reason, closes;
	long long deadline, due;
	uint8_t tx[65], tx_len, tx_num, segment, tx_fcs;
	uint8_t rx[65], rx_len, rx_num, rx_fcs, received, ack, delivered;
};

int pb_open(struct pb_link *l, const uint8_t uuid[16], long long now);
int pb_send(struct pb_link *l, const uint8_t *p, size_t n, long long now);
void pb_close(struct pb_link *l, uint8_t reason, long long now);
/* Returns the completed provisioning PDU length in l->rx, once per transaction. */
int pb_receive(struct pb_link *l, const uint8_t *ad, size_t len, long long now);
/* Return one whole AD structure for an available advertising slot, or 0. */
size_t pb_next(struct pb_link *l, long long now, uint8_t ad[31]);
