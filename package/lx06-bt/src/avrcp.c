#include "avrcp.h"
#include <string.h>

#define PID 0x110E
#define PANEL 0x48		/* subunit type panel, id 0 */
#define OP_VENDOR 0x00
#define OP_UNIT_INFO 0x30
#define OP_SUBUNIT_INFO 0x31
#define OP_PASS_THROUGH 0x7C
#define PDU_REGISTER_NOTIFICATION 0x31
#define EV_PLAYBACK_STATUS 0x01

enum { CONTROL = 0x0, NOTIFY = 0x3, NOT_IMPLEMENTED = 0x8, STABLE = 0xC, CHANGED = 0xD, INTERIM = 0xF };

void avrcp_reset(struct avrcp *a)
{
	memset(a, 0, sizeof *a);
	a->status = AVRCP_UNKNOWN;
}

static size_t command(struct avrcp *a, uint8_t type, uint8_t op, const uint8_t *body, size_t n, uint8_t *out)
{
	out[0] = (uint8_t)(a->label << 4);	/* single packet, command */
	a->label = (a->label + 1) & 15;
	out[1] = PID >> 8;
	out[2] = PID & 0xff;
	out[3] = type;
	out[4] = PANEL;
	out[5] = op;
	memcpy(out + 6, body, n);
	return 6 + n;
}

size_t avrcp_watch(struct avrcp *a, uint8_t *out)
{
	static const uint8_t b[] = { 0x00, 0x19, 0x58, PDU_REGISTER_NOTIFICATION, 0, 0, 5, EV_PLAYBACK_STATUS, 0, 0, 0, 0 };
	return command(a, NOTIFY, OP_VENDOR, b, sizeof b, out);
}

size_t avrcp_key(struct avrcp *a, uint8_t key, int down, uint8_t *out)
{
	const uint8_t b[] = { (uint8_t)(down ? key : key | 0x80), 0 };
	return command(a, CONTROL, OP_PASS_THROUGH, b, sizeof b, out);
}

size_t avrcp_packet(struct avrcp *a, const uint8_t *in, size_t n, uint8_t *out)
{
	if (n < 3 || (in[0] & 0x0c)) return 0;		/* fragments: nothing we asked for is that long */
	int response = in[0] & 2;
	if ((in[1] << 8 | in[2]) != PID) {
		if (response) return 0;
		out[0] = (uint8_t)((in[0] & 0xf0) | 3);		/* response, invalid profile */
		out[1] = in[1];
		out[2] = in[2];
		return 3;
	}
	if (n < 6) return 0;
	if (response) {
		static const uint8_t id[] = { 0x00, 0x19, 0x58, PDU_REGISTER_NOTIFICATION, 0 };
		uint8_t type = in[3] & 15;
		if (n < 15 || in[5] != OP_VENDOR || memcmp(in + 6, id, sizeof id) || in[13] != EV_PLAYBACK_STATUS ||
		    (type != INTERIM && type != CHANGED))
			return 0;
		int now = in[14] == 0xff ? AVRCP_UNKNOWN : in[14];
		if (type == CHANGED && now == AVRCP_PLAYING && a->status != AVRCP_PLAYING) a->began = 1;
		a->status = now;
		return type == CHANGED ? avrcp_watch(a, out) : 0;	/* each registration tells of one change */
	}
	/* the phone's own requests: only what every unit has to answer */
	size_t len = n < AVRCP_MAX ? n : AVRCP_MAX;
	memcpy(out, in, len);
	out[0] = (uint8_t)((in[0] & 0xf0) | 2);
	out[3] = NOT_IMPLEMENTED;
	if (in[5] == OP_UNIT_INFO) {
		static const uint8_t b[] = { STABLE, 0xff, OP_UNIT_INFO, 0x07, PANEL, 0x00, 0x19, 0x58 };
		memcpy(out + 3, b, sizeof b);
		return 3 + sizeof b;
	}
	if (in[5] == OP_SUBUNIT_INFO) {
		static const uint8_t b[] = { STABLE, 0xff, OP_SUBUNIT_INFO, 0x07, PANEL, 0xff, 0xff, 0xff };
		memcpy(out + 3, b, sizeof b);
		return 3 + sizeof b;
	}
	return len;
}
