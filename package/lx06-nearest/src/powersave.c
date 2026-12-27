#include "powersave.h"
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct msg { struct nlmsghdr n; struct genlmsghdr g; char attr[64]; };

static void add(struct msg *m, int type, const void *data, int len)
{
	struct nlattr *a = (struct nlattr *)((char *)m + NLMSG_ALIGN(m->n.nlmsg_len));
	a->nla_type = type;
	a->nla_len = NLA_HDRLEN + len;
	memcpy((char *)a + NLA_HDRLEN, data, len);
	m->n.nlmsg_len = NLMSG_ALIGN(m->n.nlmsg_len) + NLA_ALIGN(a->nla_len);
}

/* Sends m and waits for its acknowledgement; *id: the family id, if the answer has one */
static int request(int fd, struct msg *m, int family, int cmd, uint16_t *id)
{
	_Alignas(struct nlmsghdr) char buf[8192];
	m->n.nlmsg_type = family;
	m->n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	m->g.cmd = cmd;
	m->g.version = 1;
	if (send(fd, m, m->n.nlmsg_len, 0) < 0) return -errno;
	for (;;) {
		int n = recv(fd, buf, sizeof buf, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return n ? -errno : -EIO;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
			for (unsigned o = NLMSG_LENGTH(GENL_HDRLEN); id && o + NLA_HDRLEN <= h->nlmsg_len;) {
				struct nlattr *a = (struct nlattr *)((char *)h + o);
				if (a->nla_len < NLA_HDRLEN) break;
				if (a->nla_type == CTRL_ATTR_FAMILY_ID) memcpy(id, (char *)a + NLA_HDRLEN, 2);
				o += NLA_ALIGN(a->nla_len);
			}
		}
	}
}

int power_save(const char *iface, int on)
{
	uint16_t family = 0;
	uint32_t index = if_nametoindex(iface), state = on ? NL80211_PS_ENABLED : NL80211_PS_DISABLED;
	if (!index) return -ENODEV;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0) return -errno;
	struct msg m = { .n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN) };
	add(&m, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	int r = request(fd, &m, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, &family);
	if (!r && !family) r = -ENOENT;
	if (!r) {
		m = (struct msg){ .n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN) };
		add(&m, NL80211_ATTR_IFINDEX, &index, 4);
		add(&m, NL80211_ATTR_PS_STATE, &state, 4);
		r = request(fd, &m, family, NL80211_CMD_SET_POWER_SAVE, NULL);
	}
	close(fd);
	return r;
}
