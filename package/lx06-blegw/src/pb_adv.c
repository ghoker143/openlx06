#include "pb_adv.h"
#include <openssl/rand.h>
#include <string.h>

/* Generic Provisioning PDU FCS, CRC-8/ROHC with complemented result. */
static uint8_t fcs(const uint8_t *p, size_t n)
{
	uint8_t x = 0xff;
	while (n--) {
		x ^= *p++;
		for (int i = 0; i < 8; i++) x = (x >> 1) ^ ((x & 1) ? 0xe0 : 0);
	}
	return (uint8_t)~x;
}

/* First segment carries 20 bytes, each continuation another 23. */
static unsigned last(unsigned n) { return n <= 20 ? 0 : 1 + (n - 21) / 23; }

int pb_open(struct pb_link *l, const uint8_t uuid[16], long long now)
{
	if (l->state != PB_IDLE && l->state != PB_DONE) return -1;
	uint8_t id[4];
	if (RAND_bytes(id, 4) != 1 || !memcmp(id, (uint8_t[4]){0}, 4)) return -1;
	*l = (struct pb_link){ .state = PB_OPENING, .rx_num = 0x80, .deadline = now + 10000, .due = now };
	memcpy(l->link, id, 4);
	memcpy(l->uuid, uuid, 16);
	return 0;
}

int pb_send(struct pb_link *l, const uint8_t *p, size_t n, long long now)
{
	if (l->state != PB_OPEN || l->tx_len || !n || n > sizeof l->tx) return -1;
	memcpy(l->tx, p, n);
	l->tx_len = n;
	l->tx_fcs = fcs(p, n);
	l->segment = 0;
	l->due = now;
	l->deadline = now + 30000;
	return 0;
}

void pb_close(struct pb_link *l, uint8_t reason, long long now)
{
	if (l->state != PB_OPEN && l->state != PB_OPENING) return;
	l->state = PB_CLOSING;
	l->reason = reason;
	l->due = now;
	l->tx_len = 0;
}

static void tx_ack(struct pb_link *l)
{
	l->tx_num = (l->tx_num + 1) & 0x7f;
	l->tx_len = 0;
}

int pb_receive(struct pb_link *l, const uint8_t *ad, size_t len, long long now)
{
	if (len < 8 || len > 31 || ad[0] != len - 1 || ad[1] != 0x29 || memcmp(l->link, ad + 2, 4)) return 0;
	if (l->state != PB_OPENING && l->state != PB_OPEN) return 0;
	unsigned num = ad[6], ctl = ad[7], seg = ctl >> 2;
	if (ctl == 0x0b && !num && len == 9 && ad[8] <= 2) {
		l->state = PB_DONE;
		l->reason = ad[8];
		return 0;
	}
	if (l->state == PB_OPENING) {
		if (ctl == 7 && !num && len == 8) { l->state = PB_OPEN; l->deadline = now + 60000; }
		return 0;
	}
	if (ctl == 1 && len == 8 && l->tx_len && num == l->tx_num) {
		tx_ack(l);
		return 0;
	}
	if (ctl & 1 || num < 0x80) return 0;
	if (l->delivered && num == (0x80 | ((l->rx_num - 1) & 0x7f))) {
		l->ack = num;
		return 0;
	}
	if (num != l->rx_num) return 0;
	if (!(ctl & 2)) {
		if (len < 12 || ad[8] || !ad[9] || ad[9] > sizeof l->rx || last(ad[9]) != seg) return 0;
		if (len != (seg ? 31u : 11u + ad[9])) return 0;
		if (l->rx_len != ad[9] || l->rx_fcs != ad[10]) l->received = 0;
		l->rx_len = ad[9];
		l->rx_fcs = ad[10];
		memcpy(l->rx, ad + 11, len - 11);
		l->received |= 1;
	} else {
		if (!seg || seg > last(l->rx_len)) return 0;
		unsigned off = 20 + 23 * (seg - 1);
		unsigned n = l->rx_len - off;
		if (len != 8 + (n > 23 ? 23 : n)) return 0;
		memcpy(l->rx + off, ad + 8, len - 8);
		l->received |= 1u << seg;
	}
	if (l->received != (1u << (last(l->rx_len) + 1)) - 1) return 0;
	int n = l->rx_len;
	l->received = l->rx_len = 0;
	if (fcs(l->rx, n) != l->rx_fcs) return 0;
	l->ack = num;
	l->rx_num = 0x80 | ((num + 1) & 0x7f);
	l->delivered = 1;
	if (l->tx_len) tx_ack(l); /* the response also confirms the request */
	l->deadline = now + 60000;
	return n;
}

size_t pb_next(struct pb_link *l, long long now, uint8_t ad[31])
{
	if (l->state == PB_IDLE || l->state == PB_DONE) return 0;
	if (now >= l->deadline) pb_close(l, 1, now);
	ad[1] = 0x29;
	memcpy(ad + 2, l->link, 4);
	ad[6] = 0;
	if (l->ack) {
		ad[6] = l->ack;
		l->ack = 0;
		ad[7] = 1;
		ad[0] = 7;
	} else if (now < l->due) return 0;
	else if (l->state == PB_OPENING) {
		ad[0] = 23; ad[7] = 3;
		memcpy(ad + 8, l->uuid, 16);
		l->due = now + 500;
	} else if (l->state == PB_CLOSING) {
		ad[0] = 8; ad[7] = 0x0b; ad[8] = l->reason;
		if (++l->closes == 3) l->state = PB_DONE;
		l->due = now + 150;
	} else if (l->tx_len) {
		ad[6] = l->tx_num;
		unsigned end = last(l->tx_len), seg = l->segment;
		unsigned off = seg ? 20 + 23 * (seg - 1) : 0;
		unsigned header = seg ? 8 : 11;
		unsigned n = l->tx_len - off;
		if (n > 31 - header) n = 31 - header;
		ad[0] = header + n - 1;
		ad[7] = seg ? (seg << 2) | 2 : end << 2;
		if (!seg) { ad[8] = 0; ad[9] = l->tx_len; ad[10] = l->tx_fcs; }
		memcpy(ad + header, l->tx + off, n);
		l->segment = seg == end ? 0 : seg + 1;
		l->due = now + (seg == end ? 500 : 0);
	} else return 0;
	return ad[0] + 1;
}
