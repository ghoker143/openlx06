/* lx06-bt: the speaker as a classic Bluetooth A2DP sink, and its switch/status for the Mi Home app.
 *
 * No BlueZ: the kernel keeps the controller, ACL links, SSP pairing and L2CAP. This process
 *   - sets the classic state over the management socket (mgmt.c): name, class "loudspeaker", SSP Just Works
 *     (NoInputNoOutput), connectable while switched on, discoverable + bondable only in a pairing window
 *     (bt.pair_window s, opened by switching on), answers pairing confirmations and keeps the link keys in
 *     /data/lx06/bt/devices (keys.c);
 *   - serves SDP on L2CAP PSM 1 (sdp.c: the AudioSink record) and AVDTP on PSM 25 (avdtp.c: one SBC sink
 *     endpoint), one phone at a time;
 *   - decodes the media (SBC or AAC) into lx06-sound as a live "media" source (a2dp.c);
 *   - controls the phone's player over AVRCP on PSM 23 (avrcp.c): the phone connects, or we do 2 s after the
 *     stream opened. When other media takes over in lx06-sound the phone is paused.
 * For the other services on lx06-miot's bus:
 *   ubus.mibt.media {"action":"play"|"pause"|"stop"|"next"|"previous"|"status"}
 *                                         -> {"code":0,"playing":bool,"control":bool}   (code 1: no control)
 *   event local.bt_media {"playing":bool,"control":bool}   control: the phone takes such commands
 * The app's Bluetooth speaker page reaches it via lx06-miot (ubus.mibt.status / enable / disconnect /
 * unpair {"mac":..}); the stock app sends enable as {"btmode":"classic","connect":1,"discover":0} or action open/close.
 * lx06-blegw's raw-HCI LE scanning is left untouched: no HCI reset, no power cycling, no user channel.
 */
#define _GNU_SOURCE
#include "a2dp.h"
#include "avdtp.h"
#include "avrcp.h"
#include "backend.h"
#include "keys.h"
#include "mgmt.h"
#include "sdp.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define BUS_RETRY_MS 3000
#define MGMT_RETRY_MS 5000
#define MAX_SDP 2
#define MAX_LINKS 4
#define DIAL_TIMEOUT_MS 15000
#define CTL_DELAY_MS 2000	/* the phone usually opens the control channel itself */

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_L2CAP 0
#define SOL_BLUETOOTH 274
#define BT_SECURITY 4
#define BT_SECURITY_SDP 0
#define BT_SECURITY_MEDIUM 2
#define SOL_L2CAP 6
#define L2CAP_OPTIONS 0x01

struct sockaddr_l2 {
	uint16_t l2_family;
	uint16_t l2_psm;
	uint8_t l2_bdaddr[6];
	uint16_t l2_cid;
	uint8_t l2_bdaddr_type;
};

struct l2cap_options {
	uint16_t omtu, imtu, flush_to;
	uint8_t mode, fcs, max_tx;
	uint16_t txwin_size;
};

/* an ACL link the kernel reported, with the name from its EIR */
struct link { uint8_t addr[6]; char name[64]; };

struct bt {
	struct config *cfg;
	struct mgmt m;
	int mgmt_ready;
	long long mgmt_retry;
	int bus;
	long long bus_retry;

	struct bt_dev dev[BT_MAX_DEVICES];	/* paired phones, most recent first */
	int ndev;
	struct link link[MAX_LINKS];
	int nlink;
	long long pair_until;		/* timed pairing window (action open): discoverable + bondable until then */
	int discover;			/* the App's "allow discovery": discoverable + bondable while on */

	int l2_enabled;
	long long l2_retry;
	int sdp_l, avdtp_l;
	int sdp[MAX_SDP];
	uint16_t sdp_mtu[MAX_SDP];
	int sig, media, expect_media;
	uint8_t peer[6];
	int dial;			/* outgoing AVDTP signalling connect in progress (App "connect"), or -1 */
	uint8_t dial_addr[6];
	long long dial_until;
	struct avdtp av;
	struct a2dp sink;

	int ctl_l, ctl, ctl_dial;	/* AVRCP: listening, connected, being connected by us */
	long long ctl_at;		/* when to connect it ourselves, 0: not */
	struct avrcp rc;
	int told;			/* last local.bt_media: playing | control << 1, -1 none */
};

static volatile sig_atomic_t quit;
static void on_signal(int sig) { (void)sig; quit = 1; }

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const char *state_path(const struct bt *b)
{
	return config_get(b->cfg, "bt.state_file", "/data/lx06/bt.state");
}

static int read_state(const struct bt *b, const char *key)
{
	struct config *s = config_load(state_path(b));
	int v = config_int(s, key, 0) ? 1 : 0;
	config_free(s);
	return v;
}

static int write_state(const struct bt *b, int enabled, int discover)
{
	const char *path = state_path(b);
	char tmp[512];
	if (snprintf(tmp, sizeof tmp, "%s.XXXXXX", path) >= (int)sizeof tmp) return -1;
	int fd = mkstemp(tmp);
	if (fd < 0) return -1;
	FILE *f = fdopen(fd, "w");
	int bad = 0;
	if (!f || fprintf(f, "enabled = %d\ndiscover = %d\n", enabled ? 1 : 0, discover ? 1 : 0) < 0 || fflush(f) || fsync(fileno(f))) bad = 1;
	if (f ? fclose(f) : (close(fd), 1)) bad = 1;
	if (bad || rename(tmp, path)) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

/* The name the stock status shows: config mibt.name / bt.name, else 小爱音箱-<last four SN chars>. */
static void speaker_name(const struct bt *b, char *out, size_t len)
{
	const char *name = config_get(b->cfg, "bt.name", NULL);
	if (name && *name) { snprintf(out, len, "%s", name); return; }
	const char *miot_conf = access("/data/lx06/miot.conf", R_OK) == 0 ? "/data/lx06/miot.conf" : "/etc/lx06/miot.conf";
	struct config *mc = config_load(miot_conf);
	name = config_get(mc, "mibt.name", NULL);
	if (name && *name) { snprintf(out, len, "%s", name); config_free(mc); return; }
	struct config *id = config_load(config_get(mc, "aivs.identity", "/data/lx06/aivs.id"));
	const char *sn = config_get(id, "sn", "");
	snprintf(out, len, "小爱音箱-%s", strlen(sn) >= 4 ? sn + strlen(sn) - 4 : "LX06");
	config_free(id);
	config_free(mc);
}

static cJSON *ubus_reply(int code, cJSON *info)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "code", code);
	if (info) {
		char *s = cJSON_PrintUnformatted(info);
		cJSON_AddStringToObject(r, "info", s ? s : "{}");
		free(s);
		cJSON_Delete(info);
	}
	return r;
}


static const char *devices_path(const struct bt *b)
{
	return config_get(b->cfg, "bt.devices_file", "/data/lx06/bt/devices");
}

static long long pair_window_ms(const struct bt *b)
{
	return (long long)config_int(b->cfg, "bt.pair_window", 180) * 1000;
}

static int streaming(const struct bt *b) { return b->sink.sound >= 0; }

static int link_find(const struct bt *b, const uint8_t addr[6])
{
	for (int i = 0; i < b->nlink; i++)
		if (!memcmp(b->link[i].addr, addr, 6)) return i;
	return -1;
}

static cJSON *status_reply(const struct bt *b)
{
	uint32_t cur = b->m.fd >= 0 ? b->m.current : 0;
	int connect = (cur & MGMT_SETTING_CONNECTABLE) ? 1 : 0;
	int discover = (cur & MGMT_SETTING_DISCOVERABLE) ? 1 : 0;
	char name[96];
	speaker_name(b, name, sizeof name);
	cJSON *info = cJSON_CreateObject();
	cJSON_AddNumberToObject(info, "role", 2);
	cJSON_AddNumberToObject(info, "operation_state", 0);
	cJSON_AddNumberToObject(info, "operation_result", 0);
	cJSON_AddStringToObject(info, "mesh_is_support", "true");
	cJSON_AddNumberToObject(info, "playing", streaming(b) ? 1 : 0);
	/* stock bluez_mibt_classical reports enable=true only while both connectable and discoverable */
	cJSON_AddStringToObject(info, "enable", connect && discover ? "true" : "false");
	cJSON_AddNumberToObject(info, "connect", connect);
	cJSON_AddNumberToObject(info, "discover", discover);
	cJSON_AddStringToObject(info, "btname", name);
	cJSON *list = cJSON_AddArrayToObject(info, "devices_list");
	for (int i = 0; i < b->ndev; i++) {
		char a[18];
		bt_addr_str(b->dev[i].addr, a);
		cJSON *d = cJSON_CreateObject();
		cJSON_AddStringToObject(d, "bdaddr", a);
		cJSON_AddStringToObject(d, "name", b->dev[i].name);
		/* stock: the string "true"/"false" (json_object_new_string at 0x19760), not a number */
		cJSON_AddStringToObject(d, "connect", link_find(b, b->dev[i].addr) >= 0 ? "true" : "false");
		cJSON_AddItemToArray(list, d);
	}
	return ubus_reply(0, info);
}

static int json_bit(const cJSON *v, int *out)
{
	if (cJSON_IsBool(v)) { *out = cJSON_IsTrue(v) ? 1 : 0; return 0; }
	if (cJSON_IsNumber(v) && (v->valuedouble == 0 || v->valuedouble == 1)) { *out = v->valueint; return 0; }
	return -1;
}

/* ---------- pairing window ---------- */

/* Inquiry scan while discoverable. lx06-blegw scans LE most of the time, and the default inquiry scan
 * (11.25 ms every 1.28 s, standard) then rarely gets the radio: phones did not find the speaker. During the
 * pairing window: interlaced (both trains back to back) and 22.5 ms every 320 ms; defaults afterwards.
 * The kernel does not manage these, so they are sent as raw HCI commands (queued by the kernel). */
static void inquiry_scan(const struct bt *b, int fast)
{
	if (!config_int(b->cfg, "bt.fast_inquiry", 1)) return;
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, 1 /* BTPROTO_HCI */);
	struct { uint16_t family, dev, channel; } a = { AF_BLUETOOTH, (uint16_t)(b->m.index < 0 ? 0 : b->m.index), 0 };
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a)) {
		fprintf(stderr, "bt: raw HCI unavailable (%s)\n", strerror(errno));
		if (fd >= 0) close(fd);
		return;
	}
	uint16_t iv = fast ? 0x0200 : 0x0800, win = fast ? 0x0024 : 0x0012;
	uint8_t type[5] = { 0x01, 0x43, 0x0c, 1, fast ? 1 : 0 };	/* Write Inquiry Scan Type */
	uint8_t act[8] = { 0x01, 0x1e, 0x0c, 4, (uint8_t)iv, (uint8_t)(iv >> 8), (uint8_t)win, (uint8_t)(win >> 8) };
	if (write(fd, type, sizeof type) != (ssize_t)sizeof type || write(fd, act, sizeof act) != (ssize_t)sizeof act)
		fprintf(stderr, "bt: inquiry scan setting failed (%s)\n", strerror(errno));
	close(fd);
}

/* timed: a pairing window of bt.pair_window s (closed by the first pairing); else until switched off */
static int pair_open(struct bt *b, int timed)
{
	int rc = mgmt_set_bondable(&b->m, 1);
	if (!rc && !(b->m.current & MGMT_SETTING_DISCOVERABLE)) rc = mgmt_set_discoverable(&b->m, 1);
	if (rc) { fprintf(stderr, "bt: pairing window failed (%d)\n", rc); return rc; }
	b->pair_until = timed ? now_ms() + pair_window_ms(b) : 0;
	inquiry_scan(b, 1);
	if (timed) fprintf(stderr, "bt: pairing open for %lld s\n", pair_window_ms(b) / 1000);
	else fprintf(stderr, "bt: discoverable\n");
	return 0;
}

static void pair_close(struct bt *b, const char *why)
{
	if (!b->mgmt_ready) return;
	int was = b->pair_until != 0 || (b->m.current & MGMT_SETTING_DISCOVERABLE);
	b->pair_until = 0;
	if (b->m.current & MGMT_SETTING_DISCOVERABLE) mgmt_set_discoverable(&b->m, 0);
	if (b->m.current & MGMT_SETTING_BONDABLE) mgmt_set_bondable(&b->m, 0);
	if (was) inquiry_scan(b, 0);
	if (was) fprintf(stderr, "bt: pairing closed (%s)\n", why);
}

/* ---------- audio connections ---------- */

static void close_fd(int *fd)
{
	if (*fd >= 0) close(*fd);
	*fd = -1;
}

static void drop_media(struct bt *b)
{
	a2dp_stop(&b->sink);
	close_fd(&b->media);
}

static void drop_ctl(struct bt *b)
{
	close_fd(&b->ctl);
	close_fd(&b->ctl_dial);
	b->ctl_at = 0;
	avrcp_reset(&b->rc);
}

static void drop_signal(struct bt *b)
{
	drop_ctl(b);
	drop_media(b);
	close_fd(&b->sig);
	b->expect_media = 0;
	avdtp_reset(&b->av);
}

static void drop_peer(struct bt *b)
{
	close_fd(&b->dial);
	if (b->sig >= 0 && b->mgmt_ready) mgmt_disconnect(&b->m, b->peer, BDADDR_BREDR);
	drop_signal(b);
}

static void dial_cancel(struct bt *b, const char *why)
{
	if (b->dial < 0) return;
	char s[18];
	bt_addr_str(b->dial_addr, s);
	fprintf(stderr, "bt: connecting %s failed (%s)\n", s, why);
	close_fd(&b->dial);
}

/* start connecting; the socket becomes writable when it is decided. -1: failed at once */
static int l2_dial(const uint8_t addr[6], uint16_t psm)
{
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_L2CAP);
	if (fd < 0) return -1;
	struct { uint8_t level, key_size; } sec = { BT_SECURITY_MEDIUM, 0 };
	struct l2cap_options o;
	socklen_t ol = sizeof o;
	if (!getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol)) {
		o.imtu = 1024;
		setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, sizeof o);
	}
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = psm };
	memcpy(a.l2_bdaddr, addr, 6);
	if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof sec) ||
	    (connect(fd, (struct sockaddr *)&a, sizeof a) && errno != EINPROGRESS)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* App "connect": open the AVDTP signalling channel to a paired phone (the kernel brings up the ACL link and
 * authenticates with the stored key); the phone then configures and opens the stream as with an incoming
 * connection */
static int dial_start(struct bt *b, const uint8_t addr[6])
{
	int fd = l2_dial(addr, AVDTP_PSM);
	if (fd < 0) return -1;
	b->dial = fd;
	memcpy(b->dial_addr, addr, 6);
	b->dial_until = now_ms() + DIAL_TIMEOUT_MS;
	return 0;
}

static void dial_done(struct bt *b)
{
	int err = 0;
	socklen_t el = sizeof err;
	if (getsockopt(b->dial, SOL_SOCKET, SO_ERROR, &err, &el)) err = errno;
	if (err) { dial_cancel(b, strerror(err)); return; }
	char s[18];
	bt_addr_str(b->dial_addr, s);
	if (b->sig >= 0) {	/* the phone connected to us meanwhile */
		close_fd(&b->dial);
		return;
	}
	b->sig = b->dial;
	b->dial = -1;
	memcpy(b->peer, b->dial_addr, 6);
	avdtp_reset(&b->av);
	fprintf(stderr, "bt: %s audio signalling (connected by us)\n", s);
}

/* ---------- the phone's player ---------- */

static void ctl_send(struct bt *b, const uint8_t *p, size_t n)
{
	if (n && b->ctl >= 0 && send(b->ctl, p, n, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
		fprintf(stderr, "bt: remote control lost (%s)\n", strerror(errno));
		close_fd(&b->ctl);
		avrcp_reset(&b->rc);
	}
}

static int ctl_key(struct bt *b, uint8_t key)
{
	uint8_t out[AVRCP_MAX];
	for (int down = 1; down >= 0; down--) ctl_send(b, out, avrcp_key(&b->rc, key, down, out));
	return b->ctl >= 0 ? 0 : -1;
}

static void ctl_up(struct bt *b, int fd)
{
	uint8_t out[AVRCP_MAX];
	close_fd(&b->ctl);
	close_fd(&b->ctl_dial);
	b->ctl = fd;
	b->ctl_at = 0;
	avrcp_reset(&b->rc);
	fprintf(stderr, "bt: remote control connected\n");
	ctl_send(b, out, avrcp_watch(&b->rc, out));
}

static void ctl_dial_done(struct bt *b)
{
	int err = 0, fd = b->ctl_dial;
	socklen_t el = sizeof err;
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el)) err = errno;
	b->ctl_dial = -1;
	if (!err && b->ctl < 0) { ctl_up(b, fd); return; }
	if (err) fprintf(stderr, "bt: no remote control (%s)\n", strerror(err));
	close(fd);
}

static void ctl_in(struct bt *b)
{
	uint8_t in[1024], out[AVRCP_MAX];
	ssize_t n = recv(b->ctl, in, sizeof in, MSG_DONTWAIT);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
		close_fd(&b->ctl);
		avrcp_reset(&b->rc);
		return;
	}
	ctl_send(b, out, avrcp_packet(&b->rc, in, (size_t)n, out));
	if (b->rc.began) {	/* somebody pressed play: no need to wait whether it is only a notification sound */
		b->rc.began = 0;
		a2dp_take(&b->sink);
	}
}

/* audio arrives, and the phone does not say it is only winding down */
static int playing(const struct bt *b)
{
	return streaming(b) && (b->rc.status == AVRCP_UNKNOWN || b->rc.status == AVRCP_PLAYING);
}

static cJSON *media_state(const struct bt *b)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddBoolToObject(m, "playing", playing(b));
	cJSON_AddBoolToObject(m, "control", b->ctl >= 0);
	return m;
}

static cJSON *media_reply(struct bt *b, const cJSON *p)
{
	static const struct { const char *name; uint8_t key; } keys[] = {
		{ "play", AVRCP_PLAY }, { "pause", AVRCP_PAUSE }, { "stop", AVRCP_STOP }, { "next", AVRCP_NEXT },
		{ "previous", AVRCP_PREVIOUS } };
	const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(p, "action"));
	int code = action && !strcmp(action, "status") ? 0 : 1;
	for (size_t i = 0; action && i < sizeof keys / sizeof *keys; i++)
		if (!strcmp(action, keys[i].name)) code = ctl_key(b, keys[i].key) ? 1 : 0;
	/* without a playback status nothing will tell us that it began */
	if (!code && !strcmp(action, "play") && b->rc.status == AVRCP_UNKNOWN) a2dp_take(&b->sink);
	cJSON *r = media_state(b);
	cJSON_AddNumberToObject(r, "code", code);
	return r;
}

/* ---------- App requests ---------- */

static void rollback(struct bt *b, int old_connect, int old_discover)
{
	if (!b->mgmt_ready) return;
	int cur_connect = (b->m.current & MGMT_SETTING_CONNECTABLE) ? 1 : 0;
	int cur_discover = (b->m.current & MGMT_SETTING_DISCOVERABLE) ? 1 : 0;
	if (!old_discover && cur_discover) mgmt_set_discoverable(&b->m, 0);
	if (old_connect != cur_connect) mgmt_set_connectable(&b->m, old_connect);
	if (old_discover && !(b->m.current & MGMT_SETTING_DISCOVERABLE)) mgmt_set_discoverable(&b->m, 1);
	if (!(b->m.current & MGMT_SETTING_DISCOVERABLE)) b->pair_until = 0;
}

/* The App's two switches: "connect" (the Bluetooth speaker on/off: connectable, paired phones can connect)
 * and "discover" (allow discovery: new phones can find and pair it, for as long as it is on). Both persist.
 * action open (button / voice) opens a timed pairing window instead; action close switches everything off. */
static cJSON *enable_reply(struct bt *b, cJSON *p)
{
	const char *mode = cJSON_GetStringValue(cJSON_GetObjectItem(p, "btmode"));
	const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(p, "action"));
	if (mode && strcmp(mode, "classic")) return ubus_reply(1, NULL);
	if (!b->mgmt_ready || b->m.fd < 0) return ubus_reply(1, NULL);

	int old_connect = (b->m.current & MGMT_SETTING_CONNECTABLE) ? 1 : 0;
	int old_discover = (b->m.current & MGMT_SETTING_DISCOVERABLE) ? 1 : 0;
	int want_connect = old_connect, want_discover = b->discover, timed = 0;
	if (action && *action) {
		if (!strcmp(action, "open")) { want_connect = 1; timed = !b->discover; }
		else if (!strcmp(action, "close")) { want_connect = 0; want_discover = 0; }
		else return ubus_reply(1, NULL);
	} else {
		cJSON *v = cJSON_GetObjectItem(p, "connect");
		if (v && json_bit(v, &want_connect)) return ubus_reply(1, NULL);
		v = cJSON_GetObjectItem(p, "discover");
		if (v && json_bit(v, &want_discover)) return ubus_reply(1, NULL);
	}
	if (!want_connect) want_discover = 0;

	int rc = 0;
	if (!want_connect) {
		pair_close(b, "switched off");
		drop_peer(b);
		if (old_connect) rc = mgmt_set_connectable(&b->m, 0);
	} else {
		if (!old_connect) rc = mgmt_set_connectable(&b->m, 1);
		if (!rc && (want_discover || timed)) rc = pair_open(b, !want_discover);
		else if (!rc && !want_discover && old_discover && !b->pair_until) pair_close(b, "discovery off");
	}
	if (rc) {
		fprintf(stderr, "bt: enable connect=%d discover=%d failed (%d)\n", want_connect, want_discover, rc);
		rollback(b, old_connect, old_discover);
		return ubus_reply(1, NULL);
	}
	b->discover = want_discover;
	if (write_state(b, want_connect, want_discover))
		fprintf(stderr, "bt: cannot save %s (%s)\n", state_path(b), strerror(errno));
	fprintf(stderr, "bt: set connect=%d discover=%d\n", want_connect, want_discover);
	return ubus_reply(0, NULL);
}

/* disconnect / unpair {"mac":"AA:BB:.."} (the app; "bdaddr" also accepted): unpair also forgets the key here
 * and in the kernel, and drops the link if that phone is connected. disconnect {} (the app, and the stock
 * mediaplayer) drops whatever phone is connected or being connected. */
static cJSON *device_reply(struct bt *b, cJSON *p, int unpair)
{
	uint8_t a[6];
	const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(p, "mac"));
	if (!s) s = cJSON_GetStringValue(cJSON_GetObjectItem(p, "bdaddr"));
	if (!s && !unpair && b->mgmt_ready) {
		close_fd(&b->dial);
		drop_peer(b);
		for (int i = 0; i < b->nlink; i++) mgmt_disconnect(&b->m, b->link[i].addr, BDADDR_BREDR);
		fprintf(stderr, "bt: disconnected by the App\n");
		return ubus_reply(0, NULL);
	}
	if (!s || bt_addr_parse(s, a) || !b->mgmt_ready) return ubus_reply(1, NULL);
	if (b->sig >= 0 && !memcmp(b->peer, a, 6)) drop_signal(b);
	if (unpair) {
		int i = keys_find(b->dev, b->ndev, a);
		mgmt_unpair(&b->m, a, BDADDR_BREDR);
		if (i < 0) return ubus_reply(1, NULL);
		b->ndev = keys_remove(b->dev, b->ndev, a);
		if (keys_save(devices_path(b), b->dev, b->ndev)) {
			fprintf(stderr, "bt: cannot save the paired devices\n");
			return ubus_reply(1, NULL);
		}
		fprintf(stderr, "bt: unpaired %s\n", s);
	} else
		mgmt_disconnect(&b->m, a, BDADDR_BREDR);
	return ubus_reply(0, NULL);
}

/* connect {"mac":"AA:BB:.."}: a paired phone; replaces the current one. Answers at once, the App polls status. */
static cJSON *connect_reply(struct bt *b, cJSON *p)
{
	uint8_t a[6];
	const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(p, "mac"));
	if (!s) s = cJSON_GetStringValue(cJSON_GetObjectItem(p, "bdaddr"));
	if (!s || bt_addr_parse(s, a) || !b->mgmt_ready || b->sdp_l < 0) return ubus_reply(1, NULL);
	if (!(b->m.current & MGMT_SETTING_CONNECTABLE) || keys_find(b->dev, b->ndev, a) < 0) return ubus_reply(1, NULL);
	if (b->sig >= 0 && !memcmp(b->peer, a, 6)) return ubus_reply(0, NULL);
	if (b->dial >= 0 && !memcmp(b->dial_addr, a, 6)) return ubus_reply(0, NULL);
	close_fd(&b->dial);
	if (b->sig >= 0) drop_peer(b);
	if (dial_start(b, a)) {
		fprintf(stderr, "bt: connecting %s failed (%s)\n", s, strerror(errno));
		return ubus_reply(1, NULL);
	}
	fprintf(stderr, "bt: connecting %s\n", s);
	return ubus_reply(0, NULL);
}

static int bus_connect(struct bt *b)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", config_get(b->cfg, "bt.socket", "/run/lx06/miot.sock"));
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) {
		if (fd >= 0) close(fd);
		b->bus = -1;
		b->bus_retry = now_ms() + BUS_RETRY_MS;
		return -1;
	}
	b->bus = fd;
	cJSON *m = cJSON_CreateObject(), *p;
	cJSON_AddNumberToObject(m, "id", -1);
	cJSON_AddStringToObject(m, "method", "local.register");
	p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(p, "name", "bt");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "methods"), cJSON_CreateString("ubus.mibt.*"));
	char *s = cJSON_PrintUnformatted(m);
	cJSON_Delete(m);
	if (!s) { close(fd); b->bus = -1; b->bus_retry = now_ms() + BUS_RETRY_MS; return -1; }
	int ok = send(fd, s, strlen(s), 0) == (ssize_t)strlen(s);
	free(s);
	if (!ok) { close(fd); b->bus = -1; b->bus_retry = now_ms() + BUS_RETRY_MS; return -1; }
	b->told = -1;
	return 0;
}

static void bus_send(struct bt *b, cJSON *m)
{
	char *s = cJSON_PrintUnformatted(m);
	cJSON_Delete(m);
	if (s && b->bus >= 0 && send(b->bus, s, strlen(s), MSG_NOSIGNAL) < 0) {
		close(b->bus);
		b->bus = -1;
		b->bus_retry = now_ms() + BUS_RETRY_MS;
	}
	free(s);
}

static void bus_message(struct bt *b, cJSON *m)
{
	if (!cJSON_IsObject(m)) return;
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *id = cJSON_GetObjectItem(m, "id");
	cJSON *p = cJSON_GetObjectItem(m, "params");
	if (!method || !id) return;	/* registration reply / notifications */
	cJSON *res = NULL;
	if (!strcmp(method, "ubus.mibt.status")) res = status_reply(b);
	else if (!strcmp(method, "ubus.mibt.enable")) res = enable_reply(b, p);
	else if (!strcmp(method, "ubus.mibt.disconnect")) res = device_reply(b, p, 0);
	else if (!strcmp(method, "ubus.mibt.unpair")) res = device_reply(b, p, 1);
	else if (!strcmp(method, "ubus.mibt.connect")) res = connect_reply(b, p);
	else if (!strcmp(method, "ubus.mibt.media")) res = media_reply(b, p);
	else res = ubus_reply(1, NULL);
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 0));
	cJSON_AddItemToObject(r, "result", res);
	bus_send(b, r);
}

/* local.bt_media, when it changed */
static void media_event(struct bt *b)
{
	int now = playing(b) | (b->ctl >= 0) << 1;
	if (b->bus < 0 || now == b->told) return;
	b->told = now;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "local.bt_media");
	cJSON_AddItemToObject(m, "params", media_state(b));
	bus_send(b, m);
}

static void bus_handle(struct bt *b)
{
	char buf[65536];
	ssize_t n = recv(b->bus, buf, sizeof buf - 1, MSG_DONTWAIT);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
		close(b->bus);
		b->bus = -1;
		b->bus_retry = now_ms() + BUS_RETRY_MS;
		return;
	}
	buf[n] = 0;
	cJSON *m = cJSON_Parse(buf);
	if (m) bus_message(b, m);
	cJSON_Delete(m);
}

/* ---------- management events: pairing and links ---------- */

static void eir_name(const uint8_t *e, size_t n, char *out, size_t cap)
{
	for (size_t i = 0; i + 1 < n && e[i];) {
		size_t len = e[i];
		if (i + 1 + len > n) break;
		if ((e[i + 1] == 0x09 || e[i + 1] == 0x08) && len > 1) {
			size_t k = len - 1 < cap - 1 ? len - 1 : cap - 1;
			memcpy(out, e + i + 2, k);
			out[k] = 0;
			if (e[i + 1] == 0x09) return;
		}
		i += 1 + len;
	}
}

static void on_mgmt(void *ctx, uint16_t ev, const uint8_t *p, size_t n)
{
	struct bt *b = ctx;
	char a[18] = "";
	if (n >= 6) bt_addr_str(p, a);
	switch (ev) {
	case MGMT_EV_USER_CONFIRM_REQUEST: {	/* addr type confirm_hint value */
		if (n < 12) return;
		int accept = b->pair_until != 0 || b->discover || keys_find(b->dev, b->ndev, p) >= 0;
		mgmt_user_confirm(&b->m, p, p[6], accept);
		fprintf(stderr, "bt: pairing request from %s %s\n", a, accept ? "accepted" : "refused (pairing closed)");
		break;
	}
	case MGMT_EV_PIN_CODE_REQUEST:	/* legacy PIN pairing: not offered */
		if (n < 7) return;
		mgmt_pin_code_neg(&b->m, p, p[6]);
		fprintf(stderr, "bt: legacy PIN pairing from %s refused\n", a);
		break;
	case MGMT_EV_NEW_LINK_KEY: {		/* store_hint, mgmt_link_key_info */
		if (n < 26) return;
		const uint8_t *k = p + 1;
		bt_addr_str(k, a);
		if (!p[0] || k[6] != BDADDR_BREDR) { fprintf(stderr, "bt: %s link key not stored (temporary)\n", a); return; }
		struct bt_dev d = { .key_type = k[7], .pin_len = k[24] };
		memcpy(d.addr, k, 6);
		memcpy(d.key, k + 8, 16);
		int l = link_find(b, d.addr), old = keys_find(b->dev, b->ndev, d.addr);
		if (l >= 0 && b->link[l].name[0]) snprintf(d.name, sizeof d.name, "%s", b->link[l].name);
		else if (old >= 0) snprintf(d.name, sizeof d.name, "%s", b->dev[old].name);
		b->ndev = keys_put(b->dev, b->ndev, &d);
		if (keys_save(devices_path(b), b->dev, b->ndev)) fprintf(stderr, "bt: cannot save the paired devices\n");
		fprintf(stderr, "bt: paired %s (%s)\n", a, d.name);
		if (b->pair_until) {
			b->pair_until = 0;
			if (!b->discover) pair_close(b, "paired");
		}
		break;
	}
	case MGMT_EV_DEVICE_CONNECTED: {	/* addr type flags(4) eir_len(2) eir */
		if (n < 13 || p[6] != BDADDR_BREDR) return;
		size_t el = (size_t)(p[11] | p[12] << 8);
		struct link l = { 0 };
		memcpy(l.addr, p, 6);
		if (13 + el <= n) eir_name(p + 13, el, l.name, sizeof l.name);
		int i = link_find(b, p);
		if (i < 0 && b->nlink < MAX_LINKS) i = b->nlink++;
		if (i >= 0) b->link[i] = l;
		int d = keys_find(b->dev, b->ndev, p);
		if (d >= 0 && l.name[0] && strcmp(b->dev[d].name, l.name)) {
			snprintf(b->dev[d].name, sizeof b->dev[d].name, "%s", l.name);
			keys_save(devices_path(b), b->dev, b->ndev);
		}
		fprintf(stderr, "bt: %s connected (%s)\n", a, l.name);
		break;
	}
	case MGMT_EV_DEVICE_DISCONNECTED: {
		if (n < 7) return;
		int i = link_find(b, p);
		if (i >= 0) { b->link[i] = b->link[--b->nlink]; }
		fprintf(stderr, "bt: %s disconnected (reason %d)\n", a, n > 7 ? p[7] : -1);
		break;
	}
	case MGMT_EV_AUTH_FAILED:
		if (n >= 8) fprintf(stderr, "bt: authentication with %s failed (status 0x%02x)\n", a, p[7]);
		break;
	}
}

/* class "audio/video: loudspeaker", name, SSP Just Works (NoInputNoOutput), not bondable outside the
 * pairing window, the AudioSink UUID in the EIR, and the paired phones' keys */
static void controller_setup(struct bt *b)
{
	struct { const char *what; int rc; } r[10];
	int k = 0;
	char name[96];
	speaker_name(b, name, sizeof name);
	if (b->m.supported & MGMT_SETTING_SSP) r[k++] = (typeof(r[0])){ "ssp", mgmt_set_ssp(&b->m, 1) };
	if (b->m.supported & MGMT_SETTING_SECURE_CONN)
		r[k++] = (typeof(r[0])){ "secure connections", mgmt_set_secure_conn(&b->m, 1) };
	r[k++] = (typeof(r[0])){ "io capability", mgmt_set_io_capability(&b->m, 3) };
	r[k++] = (typeof(r[0])){ "bondable", mgmt_set_bondable(&b->m, 0) };
	if (config_int(b->cfg, "bt.fast_connectable", 1))
		r[k++] = (typeof(r[0])){ "fast connectable", mgmt_set_fast_connectable(&b->m, 1) };
	r[k++] = (typeof(r[0])){ "class", mgmt_set_dev_class(&b->m, 0x04, 0x14) };
	r[k++] = (typeof(r[0])){ "name", mgmt_set_local_name(&b->m, name) };
	/* service class hint: rendering (bit 18) + audio (bit 21) */
	r[k++] = (typeof(r[0])){ "uuid", mgmt_add_uuid16(&b->m, 0x110b, 0x24) };
	b->ndev = keys_load(devices_path(b), b->dev, BT_MAX_DEVICES);
	struct mgmt_link_key keys[BT_MAX_DEVICES];
	for (int i = 0; i < b->ndev; i++) {
		memcpy(keys[i].addr, b->dev[i].addr, 6);
		keys[i].type = BDADDR_BREDR;
		keys[i].key_type = b->dev[i].key_type;
		memcpy(keys[i].val, b->dev[i].key, 16);
		keys[i].pin_len = b->dev[i].pin_len;
	}
	r[k++] = (typeof(r[0])){ "link keys", mgmt_load_link_keys(&b->m, keys, b->ndev) };
	for (int i = 0; i < k; i++)
		if (r[i].rc) fprintf(stderr, "bt: setting %s failed (%d)\n", r[i].what, r[i].rc);
	if (b->m.current & MGMT_SETTING_DISCOVERABLE) mgmt_set_discoverable(&b->m, 0);
	fprintf(stderr, "bt: \"%s\", %d paired device(s)\n", name, b->ndev);
}

static void mgmt_start(struct bt *b)
{
	if (b->m.fd >= 0) mgmt_close(&b->m);
	b->mgmt_ready = 0;
	b->m.on_event = on_mgmt;
	b->m.ctx = b;
	if (mgmt_open(&b->m)) {
		fprintf(stderr, "bt: management socket unavailable (%s)\n", strerror(errno));
		b->mgmt_retry = now_ms() + MGMT_RETRY_MS;
		return;
	}
	int rc = mgmt_read_info(&b->m);
	if (rc) {
		fprintf(stderr, "bt: controller info failed (%d)\n", rc);
		mgmt_close(&b->m);
		b->mgmt_retry = now_ms() + MGMT_RETRY_MS;
		return;
	}
	b->mgmt_ready = 1;
	b->pair_until = 0;
	if ((b->m.supported & MGMT_SETTING_BREDR) && (b->m.current & MGMT_SETTING_BREDR)) {
		controller_setup(b);
		int persisted = read_state(b, "enabled");
		if (persisted != ((b->m.current & MGMT_SETTING_CONNECTABLE) ? 1 : 0)) {
			int rc2 = mgmt_set_connectable(&b->m, persisted);
			if (rc2) fprintf(stderr, "bt: restore connectable failed (%d)\n", rc2);
		}
		b->discover = persisted && read_state(b, "discover");
		if (b->discover && pair_open(b, 0)) b->discover = 0;
	}
	fprintf(stderr, "bt: controller ready (settings 0x%x, connectable=%d)\n", b->m.current,
		(b->m.current & MGMT_SETTING_CONNECTABLE) ? 1 : 0);
}

/* ---------- L2CAP ---------- */

static int l2_listen(uint16_t psm, uint8_t level, uint16_t imtu)
{
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_L2CAP);
	if (fd < 0) return -1;
	struct { uint8_t level, key_size; } sec = { level, 0 };
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = psm };	/* little-endian host */
	struct l2cap_options o;
	socklen_t ol = sizeof o;
	if (imtu && !getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol)) {
		o.imtu = imtu;
		setsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, sizeof o);
	}
	/* level 0 (SDP) is the kernel's default for PSM 1 and cannot be set */
	if ((level && setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof sec)) ||
	    bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 2)) {
		close(fd);
		return -1;
	}
	return fd;
}

static int l2_accept(int lfd, uint8_t addr[6], uint16_t *omtu)
{
	struct sockaddr_l2 a;
	socklen_t al = sizeof a;
	int fd = accept4(lfd, (struct sockaddr *)&a, &al, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0) return -1;
	memcpy(addr, a.l2_bdaddr, 6);
	struct l2cap_options o;
	socklen_t ol = sizeof o;
	*omtu = !getsockopt(fd, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) ? o.omtu : 672;
	return fd;
}

static void l2_start(struct bt *b)
{
	if (!b->l2_enabled || b->sdp_l >= 0) return;
	sdp_init(SDP_REC_A2DP_SINK | SDP_REC_AVRCP_CT);
	if (b->ctl_l < 0) b->ctl_l = l2_listen(AVCTP_PSM, BT_SECURITY_MEDIUM, 1024);
	if (b->ctl_l < 0) fprintf(stderr, "bt: no remote control (%s)\n", strerror(errno));
	b->sdp_l = l2_listen(SDP_PSM, BT_SECURITY_SDP, 0);
	b->avdtp_l = l2_listen(AVDTP_PSM, BT_SECURITY_MEDIUM, 1024);
	if (b->sdp_l < 0 || b->avdtp_l < 0) {
		fprintf(stderr, "bt: L2CAP listen failed (%s)\n", strerror(errno));
		b->l2_retry = now_ms() + 30000;
		close_fd(&b->sdp_l);
		close_fd(&b->avdtp_l);
	}
}

static void sdp_accept(struct bt *b)
{
	uint8_t a[6];
	uint16_t mtu;
	int fd = l2_accept(b->sdp_l, a, &mtu);
	if (fd < 0) return;
	for (int i = 0; i < MAX_SDP; i++)
		if (b->sdp[i] < 0) { b->sdp[i] = fd; b->sdp_mtu[i] = mtu; return; }
	close(fd);
}

static void sdp_in(struct bt *b, int i)
{
	uint8_t in[1024], out[1024];
	ssize_t n = recv(b->sdp[i], in, sizeof in, MSG_DONTWAIT);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
		close_fd(&b->sdp[i]);
		return;
	}
	size_t r = sdp_handle(in, (size_t)n, out, sizeof out, b->sdp_mtu[i]);
	if (r && send(b->sdp[i], out, r, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) close_fd(&b->sdp[i]);
}

/* one phone at a time: the first AVDTP channel is signalling, the next one from the same phone after OPEN
 * is the media channel; anything else is refused */
static void avdtp_accept(struct bt *b)
{
	uint8_t a[6];
	uint16_t mtu;
	int fd = l2_accept(b->avdtp_l, a, &mtu);
	if (fd < 0) return;
	char s[18];
	bt_addr_str(a, s);
	if (b->sig < 0) {
		b->sig = fd;
		memcpy(b->peer, a, 6);
		avdtp_reset(&b->av);
		fprintf(stderr, "bt: %s audio signalling\n", s);
	} else if (!memcmp(b->peer, a, 6) && b->expect_media && b->media < 0) {
		b->media = fd;
		b->expect_media = 0;
	} else {
		fprintf(stderr, "bt: %s refused, another phone is connected\n", s);
		close(fd);
	}
}

static void ctl_accept(struct bt *b)
{
	uint8_t a[6];
	uint16_t mtu;
	int fd = l2_accept(b->ctl_l, a, &mtu);
	if (fd < 0) return;
	/* some phones open it before the audio signalling; the peer is not known then */
	if (b->sig >= 0 && memcmp(b->peer, a, 6)) { close(fd); return; }
	ctl_up(b, fd);
}

static void signal_in(struct bt *b)
{
	uint8_t in[1024], out[256];
	ssize_t n = recv(b->sig, in, sizeof in, MSG_DONTWAIT);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
		fprintf(stderr, "bt: audio signalling closed\n");
		drop_signal(b);
		return;
	}
	size_t r = avdtp_signal(&b->av, in, (size_t)n, out, sizeof out);
	if (r && send(b->sig, out, r, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) { drop_signal(b); return; }
	if (b->av.ev_open) {
		b->av.ev_open = 0;
		b->expect_media = 1;
		if (b->ctl < 0 && b->ctl_l >= 0) b->ctl_at = now_ms() + CTL_DELAY_MS;
	}
	if (b->av.ev_start) {
		b->av.ev_start = 0;
		a2dp_start(&b->sink, config_get(b->cfg, "bt.sound_socket", "/run/lx06/sound.sock"), &b->av);
		if (b->rc.status == AVRCP_PLAYING) a2dp_take(&b->sink);
	}
	if (b->av.ev_suspend) { b->av.ev_suspend = 0; a2dp_stop(&b->sink); }
	if (b->av.ev_close) { b->av.ev_close = 0; b->expect_media = 0; a2dp_stop(&b->sink); }
}

static void media_in(struct bt *b)
{
	static uint8_t buf[4096];
	ssize_t n = recv(b->media, buf, sizeof buf, MSG_DONTWAIT);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
		drop_media(b);
		return;
	}
	if (b->av.state == AVDTP_STREAMING) a2dp_packet(&b->sink, buf, (size_t)n);
}

static void bt_init(struct bt *b, struct config *cfg)
{
	memset(b, 0, sizeof *b);
	b->cfg = cfg;
	b->bus = -1;
	b->m.fd = -1;
	b->m.index = -1;
	b->sdp_l = b->avdtp_l = b->sig = b->media = b->dial = b->ctl_l = b->ctl = b->ctl_dial = b->told = -1;
	avrcp_reset(&b->rc);
	for (int i = 0; i < MAX_SDP; i++) b->sdp[i] = -1;
	a2dp_init(&b->sink);
	b->l2_enabled = config_int(cfg, "bt.audio", 1);
	avdtp_offer_aac(config_int(cfg, "bt.aac", 1));
}

int main(int argc, char **argv)
{
	const char *conf = "/etc/lx06/bt.conf";
	int opt, use_syslog = 0;
	if (access("/data/lx06/bt.conf", R_OK) == 0) conf = "/data/lx06/bt.conf";
	while ((opt = getopt(argc, argv, "c:Lh")) != -1) {
		if (opt == 'c') conf = optarg;
		else if (opt == 'L') use_syslog = 1;
		else { fprintf(stderr, "usage: lx06-bt [-c config] [-L]\n"); return opt == 'h' ? 0 : 2; }
	}
	if (use_syslog) {
		FILE *lg = popen("exec logger -t lx06-bt", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	struct config *cfg = config_load(conf);
	if (!cfg) { fprintf(stderr, "bt: cannot load %s\n", conf); return 1; }
	static struct bt b;
	bt_init(&b, cfg);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	mgmt_start(&b);
	l2_start(&b);
	if (b.bus < 0) bus_connect(&b);
	while (!quit) {
		long long now = now_ms();
		if (b.bus < 0 && now >= b.bus_retry) bus_connect(&b);
		if (b.m.fd < 0 && now >= b.mgmt_retry) mgmt_start(&b);
		if (b.sdp_l < 0 && now >= b.l2_retry) l2_start(&b);
		if (b.dial >= 0 && now >= b.dial_until) dial_cancel(&b, "timeout");
		if (b.ctl_at && now >= b.ctl_at) {
			b.ctl_at = 0;
			if (b.ctl < 0 && b.ctl_dial < 0) b.ctl_dial = l2_dial(b.peer, AVCTP_PSM);
		}
		media_event(&b);
		if (b.pair_until && now >= b.pair_until) {
			b.pair_until = 0;
			if (!b.discover) pair_close(&b, "timeout");
		}

		struct pollfd p[12 + MAX_SDP];
		int at_ctll = -1, at_ctl = -1, at_ctld = -1, at_sound = -1;
		int n = 0, at_bus = -1, at_mgmt = -1, at_sdpl = -1, at_avl = -1, at_sig = -1, at_media = -1, at_dial = -1, at_sdp[MAX_SDP];
		if (b.bus >= 0) { at_bus = n; p[n++] = (struct pollfd){ .fd = b.bus, .events = POLLIN }; }
		if (mgmt_pollfd(&b.m, &p[n])) at_mgmt = n++;
		if (b.sdp_l >= 0) { at_sdpl = n; p[n++] = (struct pollfd){ .fd = b.sdp_l, .events = POLLIN }; }
		if (b.avdtp_l >= 0) { at_avl = n; p[n++] = (struct pollfd){ .fd = b.avdtp_l, .events = POLLIN }; }
		if (b.sig >= 0) { at_sig = n; p[n++] = (struct pollfd){ .fd = b.sig, .events = POLLIN }; }
		if (b.dial >= 0) { at_dial = n; p[n++] = (struct pollfd){ .fd = b.dial, .events = POLLOUT }; }
		if (b.media >= 0) { at_media = n; p[n++] = (struct pollfd){ .fd = b.media, .events = POLLIN }; }
		if (b.ctl_l >= 0) { at_ctll = n; p[n++] = (struct pollfd){ .fd = b.ctl_l, .events = POLLIN }; }
		if (b.ctl >= 0) { at_ctl = n; p[n++] = (struct pollfd){ .fd = b.ctl, .events = POLLIN }; }
		if (b.ctl_dial >= 0) { at_ctld = n; p[n++] = (struct pollfd){ .fd = b.ctl_dial, .events = POLLOUT }; }
		if (b.sink.sound >= 0) { at_sound = n; p[n++] = (struct pollfd){ .fd = b.sink.sound, .events = POLLIN }; }
		for (int i = 0; i < MAX_SDP; i++) {
			at_sdp[i] = -1;
			if (b.sdp[i] >= 0) { at_sdp[i] = n; p[n++] = (struct pollfd){ .fd = b.sdp[i], .events = POLLIN }; }
		}
		int to = 1000;
		if (mgmt_pending(&b.m)) to = 0;
		if (b.ctl_at && b.ctl_at - now < to) to = b.ctl_at > now ? (int)(b.ctl_at - now) : 0;
		if (b.pair_until && b.pair_until - now < to) to = b.pair_until - now > 0 ? (int)(b.pair_until - now) : 0;
		if (b.bus < 0 && b.bus_retry - now < to) to = b.bus_retry > now ? (int)(b.bus_retry - now) : 0;
		if (b.m.fd < 0 && b.mgmt_retry - now < to) to = b.mgmt_retry > now ? (int)(b.mgmt_retry - now) : 0;
		int r = poll(p, (nfds_t)n, to);
		if (r < 0 && errno != EINTR) break;
		if (mgmt_pending(&b.m)) mgmt_handle(&b.m);
		if (r <= 0) continue;
		if (at_bus >= 0 && p[at_bus].revents) bus_handle(&b);
		if (at_mgmt >= 0 && p[at_mgmt].revents) {
			mgmt_handle(&b.m);
			if (p[at_mgmt].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				mgmt_close(&b.m);
				b.mgmt_ready = 0;
				b.mgmt_retry = now_ms() + MGMT_RETRY_MS;
			}
		}
		if (at_sound >= 0 && p[at_sound].revents && b.sink.sound == p[at_sound].fd && a2dp_displaced(&b.sink)) {
			fprintf(stderr, "bt: other media plays now, pausing the phone\n");
			ctl_key(&b, AVRCP_PAUSE);
		}
		if (at_ctl >= 0 && p[at_ctl].revents && b.ctl == p[at_ctl].fd) ctl_in(&b);
		if (at_ctld >= 0 && p[at_ctld].revents && b.ctl_dial == p[at_ctld].fd) ctl_dial_done(&b);
		if (at_ctll >= 0 && p[at_ctll].revents) ctl_accept(&b);
		if (at_media >= 0 && p[at_media].revents && b.media >= 0) media_in(&b);
		if (at_sig >= 0 && p[at_sig].revents && b.sig >= 0) signal_in(&b);
		for (int i = 0; i < MAX_SDP; i++)
			if (at_sdp[i] >= 0 && p[at_sdp[i]].revents && b.sdp[i] >= 0) sdp_in(&b, i);
		if (at_sdpl >= 0 && p[at_sdpl].revents) sdp_accept(&b);
		if (at_avl >= 0 && p[at_avl].revents) avdtp_accept(&b);
		if (at_dial >= 0 && p[at_dial].revents && b.dial >= 0) dial_done(&b);
	}
	close_fd(&b.dial);
	drop_signal(&b);
	close_fd(&b.ctl_l);
	if (b.bus >= 0) close(b.bus);
	mgmt_close(&b.m);
	config_free(b.cfg);
	return 0;
}
