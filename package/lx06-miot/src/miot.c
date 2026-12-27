/* lx06-miot: the speaker's link to Xiaomi's device cloud, the hub for the gateway services.
 *
 * Replaces the stock miio_client (OT session) + miio_helper (the speaker's own properties) and offers the
 * local bus the stock client offered on 127.0.0.1:54322/54323, as a unix socket:
 *
 *   /run/lx06/miot.sock   SOCK_SEQPACKET, one JSON message per packet; peers must be root or
 *                         miot.allow_uid (SO_PEERCRED; default lx06-agent)
 *
 * Client -> lx06-miot
 *   {"id":N,"method":"local.register","params":{"name":"mesh","methods":["miIO.ble_*"],"dids":["123","blt.*"],
 *                                                "siids":[3,4]}}
 *       claim cloud requests: by method (exact, or prefix with a trailing *), by device id (sub-devices:
 *       get/set_properties items and actions for those dids), by service id of the speaker itself.
 *   {"id":N,"method":"local.status"}                -> {"cloud":"online"|"offline","did":..,"model":..}
 *   {"id":N,"method":"local.device_get","params":{"siid":2,"piid":1}}            the speaker's own properties
 *   {"id":N,"method":"local.device_set","params":{"siid":2,"piid":1,"value":40}} (+ properties_changed up)
 *   {"id":N,"method":"local.register",...,"actions":["7.4"]} also claims single actions (siid.aiid) of the
 *       speaker itself, ahead of the owner of the whole siid (e.g. an agent takes custom_directives 7.4)
 *   {"id":N,"method":"local.devices"}               -> {"self":{did,model,cloud},"devices":[the gateway snapshot]}
 *   {"id":N,"method":"local.places","params":{"dids":[..]}} -> [{"did","name","room"}]  what the owner calls
 *       devices of the home and where they are, asked from the cloud with the speaker's own identity; unknown
 *       dids are left out; one request at a time
 *   {"id":N,"method":"local.subscribe","params":{"events":["properties_changed","event_occured",
 *       "_async.ble_event","props","local.key","local.online","local.alarm","local.ir","local.bt_media"] or ["*"]}}  copies of these
 *       reports (from any service, also while offline) arrive as
 *       {"method":"local.event","params":{"method":..,"params":..,"from":"<service>"}}; purely local ones:
 *         local.key     {"key":"play"|"volup"|"voldown"|"mute","pressed":bool}
 *         local.online  {"did":..,"online":bool}      a gateway device appeared or went away
 *         local.alarm   {"id":..,"kind":"alarm"|"timer"|"reminder","ringing":bool,"text":..}  (from lx06-alarm)
 *         local.ir      {"code":..,"freq":..}         an infrared code was sent for miIO.ir_play  (from lx06-ir)
 *         local.bt_media {"playing":bool,"control":bool}   the phone on Bluetooth; it takes commands  (from lx06-bt)
 *   {"method":"local.report","params":{"method":"properties_changed"|"event_occured","params":..}}  from the
 *       gateway: subscribers get the inner report as usual, the cloud does not (it had the raw beacon object)
 *   Local control, answered on the bus and never sent to the cloud:
 *   {"id":N,"method":"get_properties"|"set_properties","params":[{"did":..,"siid":..,"piid":..[,"value":..]}]}
 *   {"id":N,"method":"action","params":{"did":..,"siid":..,"aiid":..,"in":[{"piid":..,"value":..}]}}
 *   {"id":N,"method":"<a method a service registered, e.g. miIO.ir_play>","params":..}
 *       routed exactly like the cloud's requests: the speaker's own properties here, the rest to the service
 *       owning the did / siid / method (did missing or "" = the speaker). Items nobody owns answer -4003, so a
 *       caller can fall back to the cloud (Wi-Fi devices, IR remotes, beacons have no local control here).
 *   {"id":N,"method":"<anything else>","params":..} goes to the cloud as is (_sync.*, properties_changed,
 *       event_occured, ...); the reply comes back with the client's id ({"error":{"code":-30013}} offline)
 *   {"id":M,"result":..} / {"id":M,"error":..}     the answer to a request forwarded to this client
 * lx06-miot -> client
 *   replies; forwarded cloud requests {"id":M,"method":..,"params":..} (answer within 10 s);
 *   {"method":"local.status","params":"cloud_online"|"cloud_offline"} on changes;
 *   {"method":"local.volume","params":{"volume":N,"remote":bool}} after a volume change (remote: by the app /
 *       cloud, not through local.device_set);
 *   {"method":"local.nightmode","params":{"sleep_mode":..,"total":..,"current_total":..,"current_light":..,
 *       "current_volume":..,"volume_now":N,...}} after a settings change or schedule boundary; the same
 *       effective state is written to /run/lx06/nightmode.state for the LED hooks.
 *
 * Also renews the aivs token (_sync.voicectrl_start, half the 5-day lifetime) for lx06-assistant, reports a
 * pending bind from Wi-Fi provisioning (lx06-oobe's /data/lx06/bind.pending: bindkey/config_type in _otc.info,
 * as the stock client) and starts provisioning when the play key is held for 3 s (stock touchpad).
 * Once the cloud accepted such a bind, a child registers a new mina identity for the owner (minareg.c, the
 * stock matool_identify_and_bind_device) and the mina channel restarts with it.
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <openssl/evp.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../lx06-assistant/src/backend.h"
#include "../../lx06-assistant/src/net.h"
#include "../../lx06-audiod/src/mic_params.h"
#include "cloud.h"
#include "device.h"
#include "devlist.h"
#include "keys.h"
#include "minareg.h"
#include "https.h"
#include "mina.h"
#include "pending.h"

#define MAX_CLIENTS 16
#define MAX_PATTERNS 64
#define MAX_MSG 65536
#define FWD_TIMEOUT_MS 10000
#define UP_TIMEOUT_MS 30000
#define E_UNSUPPORTED -4003
#define E_TIMEOUT -9999

struct client {
	int fd;
	char name[32];
	char *methods[MAX_PATTERNS], *dids[MAX_PATTERNS], *actions[MAX_PATTERNS], *events[MAX_PATTERNS];
	int nmethods, ndids, nactions, nevents;
	unsigned siids;	/* bit mask, siid 1..31 */
};

/* a request of ours to the cloud: from a client (fd, its id) or internal (handler) */
struct up {
	long long cloud_id, expire;
	int fd;
	cJSON *client_id;
	void (*internal)(cJSON *reply);
	struct up *next;
};

/* a request being answered: the cloud's, an app's over mina, or a local client's (local control); whole
 * (forwarded to one client) or a property list split over owners */
struct down {
	unsigned seq;
	int local, lfd;		/* local: answer client lfd (-1 once it left) instead of the cloud */
	cJSON *id;
	int split;
	cJSON *results;		/* split: one slot per item */
	int outstanding;
	long long expire;
	struct mina_req *mreq;	/* an app request over the mina channel instead of a cloud one */
	struct down *next;
};

/* one forwarded part */
struct fwd {
	long long local_id;
	struct down *d;
	int fd;
	int slots[MAX_PATTERNS], nslots;	/* split: result positions of the items sent */
	cJSON *items;				/* split: the items sent (to fill in errors) */
	struct fwd *next;
};

static struct {
	const struct config *cfg;
	struct cloud *cloud;
	struct mina *mina;
	struct device *dev;
	int lfd;
	struct client cl[MAX_CLIENTS];
	struct up *ups;
	struct down *downs;
	struct fwd *fwds;
	struct { int requester, gateway, async; long long id, deadline; cJSON *original; const char *result; } scan;
	long long next_cloud_id, next_local_id;
	long long renew_at;
	int renewing;
	long long forced_renew_ms;	/* last renewal forced by local.renew_token */
	long long started;
	cJSON *subdevices;	/* snapshot pushed by lx06-blegw: did, pdid, name, online, type */
	int keys_fd;
	long long keys_retry_ms;
	int vol_dir;		/* physical volume key currently held: +1 up, -1 down */
	long long play_down_ms;	/* play key held since (0: up); held PLAY_HOLD_MS starts provisioning */
	int play_held;
	long long vol_next_ms;
	struct { pid_t pid; int fd, requester; cJSON *id; size_t len; char *buf; } places;	/* local.places */
	struct { pid_t pid; int wanted, tries, reload; long long retry_at; char uid[32], key[65]; } minareg;
} g;

static volatile sig_atomic_t quit;

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int send_json(int fd, cJSON *j)
{
	char *s = cJSON_PrintUnformatted(j);
	if (!s) return -1;
	int rc = send(fd, s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) < 0 ? -1 : 0;
	if (rc) fprintf(stderr, "miot: client send failed (%s)\n", strerror(errno));
	free(s);
	return rc;
}

static void send_error(int fd, const cJSON *id, int code, const char *msg)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", id ? cJSON_Duplicate(id, 1) : cJSON_CreateNull());
	cJSON *e = cJSON_AddObjectToObject(r, "error");
	cJSON_AddNumberToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", msg);
	send_json(fd, r);
	cJSON_Delete(r);
}

static int match(char *const *pat, int n, const char *s)
{
	for (int i = 0; i < n; i++) {
		size_t l = strlen(pat[i]);
		if (l && pat[i][l - 1] == '*' ? !strncmp(pat[i], s, l - 1) : !strcmp(pat[i], s)) return 1;
	}
	return 0;
}

static int owner_by_method(const char *m)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0 && match(g.cl[i].methods, g.cl[i].nmethods, m)) return g.cl[i].fd;
	return -1;
}

static int owner_by_did(const char *did)
{
	/* an exact owner wins over a gateway wildcard */
	for (int i = 0; i < MAX_CLIENTS; i++)
		for (int k = 0; g.cl[i].fd >= 0 && k < g.cl[i].ndids; k++)
			if (!strcmp(g.cl[i].dids[k], did)) return g.cl[i].fd;
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0 && match(g.cl[i].dids, g.cl[i].ndids, did)) return g.cl[i].fd;
	return -1;
}

static int owner_by_siid(int siid)
{
	if (siid < 1 || siid > 31) return -1;
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0 && (g.cl[i].siids >> siid & 1)) return g.cl[i].fd;
	return -1;
}

static int owner_by_action(int siid, int aiid)	/* "siid.aiid" claims, ahead of the siid owner */
{
	char k[24];
	snprintf(k, sizeof k, "%d.%d", siid, aiid);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0 && match(g.cl[i].actions, g.cl[i].nactions, k)) return g.cl[i].fd;
	return owner_by_siid(siid);
}

/* reports copied to local subscribers: notifications only, never _sync.* requests or their (keyed) replies */
static int mirrored(const char *method)
{
	static const char *const ev[] = { "properties_changed", "event_occured", "_async.ble_event", "props",
		"local.key", "local.online", "local.alarm", "local.ir", "local.bt_media" };
	for (size_t i = 0; i < sizeof ev / sizeof ev[0]; i++)
		if (!strcmp(method, ev[i])) return 1;
	return 0;
}

static void mirror(const char *method, const cJSON *params, int from_fd, const char *from)
{
	if (!method || !mirrored(method)) return;
	cJSON *j = NULL;
	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &g.cl[i];
		if (c->fd < 0 || c->fd == from_fd || !match(c->events, c->nevents, method)) continue;
		if (!j) {
			j = cJSON_CreateObject();
			cJSON_AddStringToObject(j, "method", "local.event");
			cJSON *p = cJSON_AddObjectToObject(j, "params");
			cJSON_AddStringToObject(p, "method", method);
			cJSON_AddItemToObject(p, "params", params ? cJSON_Duplicate(params, 1) : cJSON_CreateNull());
			cJSON_AddStringToObject(p, "from", from);
		}
		send_json(c->fd, j);
	}
	cJSON_Delete(j);
}

static void broadcast(const char *status)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "method", "local.status");
	cJSON_AddStringToObject(j, "params", status);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0) send_json(g.cl[i].fd, j);
	cJSON_Delete(j);
}

/* the volume changed; remote = by the app / cloud (the assistant answers those with the stock volume tone) */
static void volume_event(int remote)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "method", "local.volume");
	cJSON *p = cJSON_AddObjectToObject(j, "params");
	cJSON_AddNumberToObject(p, "volume", device_volume(g.dev));
	cJSON_AddBoolToObject(p, "remote", remote);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0) send_json(g.cl[i].fd, j);
	cJSON_Delete(j);
}

/* ---- upstream: requests to the cloud ---- */

static int up_send(cJSON *msg, int fd, const cJSON *client_id, void (*internal)(cJSON *))
{
	long long id = g.next_cloud_id++;
	if (g.next_cloud_id > 2000000000) g.next_cloud_id = 100000;
	cJSON *cid = client_id ? cJSON_Duplicate(client_id, 1) : NULL;	/* client_id may live in msg */
	cJSON_DeleteItemFromObject(msg, "id");
	cJSON_AddNumberToObject(msg, "id", (double)id);
	char *s = cJSON_PrintUnformatted(msg);
	int rc = s ? cloud_request(g.cloud, s) : -1;
	free(s);
	if (rc) { cJSON_Delete(cid); return -1; }
	struct up *u = calloc(1, sizeof *u);
	if (!u) { cJSON_Delete(cid); return 0; }
	u->cloud_id = id;
	u->expire = now_ms() + UP_TIMEOUT_MS;
	u->fd = fd;
	u->client_id = cid;
	u->internal = internal;
	u->next = g.ups;
	g.ups = u;
	return 0;
}

static void up_free(struct up *u)
{
	cJSON_Delete(u->client_id);
	free(u);
}

static void up_reply(cJSON *msg)
{
	cJSON *id = cJSON_GetObjectItem(msg, "id");
	if (!cJSON_IsNumber(id)) return;
	for (struct up **p = &g.ups; *p; p = &(*p)->next) {
		struct up *u = *p;
		if (u->cloud_id != (long long)id->valuedouble) continue;
		*p = u->next;
		if (u->internal) u->internal(msg);
		else if (u->fd >= 0 && u->client_id) {
			cJSON_ReplaceItemInObject(msg, "id", cJSON_Duplicate(u->client_id, 1));
			send_json(u->fd, msg);
		}
		up_free(u);
		return;
	}
}

static void notify_changed(int siid, int piid)
{
	cJSON *v = NULL;
	if (device_get(g.dev, siid, piid, &v)) return;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "properties_changed");
	cJSON *a = cJSON_AddArrayToObject(m, "params");
	cJSON *it = cJSON_CreateObject();
	cJSON_AddStringToObject(it, "did", cloud_did(g.cloud));
	cJSON_AddNumberToObject(it, "siid", siid);
	cJSON_AddNumberToObject(it, "piid", piid);
	cJSON_AddItemToObject(it, "value", v);
	cJSON_AddItemToArray(a, it);
	mirror("properties_changed", a, -1, "miot");
	if (cloud_online(g.cloud)) up_send(m, -1, NULL, NULL);
	cJSON_Delete(m);
}

/* ---- aivs token renewal (the stock miio_helper's job) ---- */

static int write_secret(const char *path, const char *text)
{
	char tmp[512];
	snprintf(tmp, sizeof tmp, "%s.new", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	size_t n = strlen(text);
	int ok = write(fd, text, n) == (ssize_t)n && write(fd, "\n", 1) == 1 && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
	return 0;
}

static long renew_in(void)
{
	FILE *f = fopen(config_get(g.cfg, "ot.time_file", "/data/lx06/miio_token_time"), "r");
	long long issued = 0;
	double life = 0;
	if (f) {
		if (fscanf(f, "%lld %lf", &issued, &life) != 2) issued = 0;
		fclose(f);
	}
	if (!issued || life <= 0) return 0;
	long long left = issued + (long long)(life / 2) - (long long)time(NULL);
	return left < 0 ? 0 : (long)left;
}

static void renew_done(cJSON *msg)
{
	cJSON *res = cJSON_GetObjectItem(msg, "result");
	const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(res, "sessionid"));
	const char *tok = cJSON_GetStringValue(cJSON_GetObjectItem(res, "token"));
	cJSON *exp = cJSON_GetObjectItem(res, "expire");
	char times[64];
	g.renewing = 0;
	g.renew_at = now_ms() + 600000;	/* retry in 10 min unless stored */
	if (!sid || !tok || !cJSON_IsNumber(exp)) {
		char *e = cJSON_PrintUnformatted(cJSON_GetObjectItem(msg, "error"));
		fprintf(stderr, "miot: _sync.voicectrl_start failed: %s\n", e ? e : "no sessionid/token");
		free(e);
		return;
	}
	snprintf(times, sizeof times, "%lld %.0f", (long long)time(NULL), exp->valuedouble);
	if (write_secret(config_get(g.cfg, "aivs.token_file", "/data/lx06/miio_token"), tok) ||
	    write_secret(config_get(g.cfg, "aivs.session_file", "/data/lx06/miio_sessionid"), sid) ||
	    write_secret(config_get(g.cfg, "ot.time_file", "/data/lx06/miio_token_time"), times)) {
		fprintf(stderr, "miot: cannot store the aivs token\n");
		return;
	}
	fprintf(stderr, "miot: aivs token renewed, valid %.0f s\n", exp->valuedouble);
	g.renew_at = now_ms() + renew_in() * 1000LL;
}

static void renew_check(void)
{
	if (!config_int(g.cfg, "ot.renew", 1) || g.renewing || !cloud_online(g.cloud) || now_ms() < g.renew_at) return;
	long left = renew_in();
	if (left > 0) { g.renew_at = now_ms() + left * 1000LL; return; }
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "_sync.voicectrl_start");
	cJSON_AddObjectToObject(m, "params");
	if (!up_send(m, -1, NULL, renew_done)) g.renewing = 1;
	cJSON_Delete(m);
}

/* ---- reports after login (as the stock client: props, _otc.info) ---- */

static void add_netif(cJSON *info)
{
	struct ifaddrs *ifa, *i;
	char ip[INET_ADDRSTRLEN] = "", mask[INET_ADDRSTRLEN] = "", mac[32] = "";
	if (getifaddrs(&ifa) == 0) {
		for (i = ifa; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || strcmp(i->ifa_name, "wlan0")) continue;
			inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
			if (i->ifa_netmask)
				inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_netmask)->sin_addr, mask, sizeof mask);
		}
		freeifaddrs(ifa);
	}
	FILE *f = fopen("/sys/class/net/wlan0/address", "r");
	if (f) {
		if (fgets(mac, sizeof mac, f)) mac[strcspn(mac, "\n")] = 0;
		fclose(f);
	}
	for (char *p = mac; *p; p++)
		if (*p >= 'a' && *p <= 'f') *p -= 32;
	cJSON_AddStringToObject(info, "mac", mac);
	cJSON_AddStringToObject(info, "wifi_mac", mac);
	cJSON *n = cJSON_AddObjectToObject(info, "netif");
	cJSON_AddStringToObject(n, "localIp", ip);
	cJSON_AddStringToObject(n, "mask", mask);
}

#define BIND_FILE "/data/lx06/bind.pending"
#define MINA_BOUND_FILE "/data/lx06/mina.bound"	/* sha256 of the bind key whose mina identity exists */
#define MINAREG_TRIES 5
#define MINAREG_RETRY_MS 60000

static cJSON *read_json(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	char buf[1024];
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	return cJSON_Parse(buf);
}

static void key_digest(const char *key, char hex[65])
{
	unsigned char h[32];
	unsigned hl = 0;
	EVP_Digest(key, strlen(key), h, &hl, EVP_sha256(), NULL);
	for (unsigned i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", h[i]);
}

/* the cloud took the bind: the owner (uid) needs a mina identity too, once per bind key */
static void minareg_want(void)
{
	cJSON *b = read_json(BIND_FILE);
	const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(b, "bind_key"));
	const cJSON *uid = cJSON_GetObjectItem(b, "uid");
	char u[32] = "", digest[65] = "", done[65] = "";
	if (cJSON_IsNumber(uid) && uid->valuedouble > 0) snprintf(u, sizeof u, "%.0f", uid->valuedouble);
	else if (cJSON_IsString(uid)) snprintf(u, sizeof u, "%s", uid->valuestring);
	if (key && *key) key_digest(key, digest);
	cJSON_Delete(b);
	if (!*u || !*digest || strspn(u, "0123456789") != strlen(u)) return;
	FILE *f = fopen(MINA_BOUND_FILE, "r");
	if (f) {
		if (!fgets(done, sizeof done, f)) *done = 0;
		fclose(f);
	}
	if (!strcmp(done, digest) || (g.minareg.wanted && !strcmp(g.minareg.key, digest))) return;
	snprintf(g.minareg.uid, sizeof g.minareg.uid, "%s", u);
	memcpy(g.minareg.key, digest, sizeof g.minareg.key);
	g.minareg.wanted = 1;
	g.minareg.tries = 0;
	g.minareg.retry_at = 0;
}

static void bind_done(cJSON *res)
{
	const cJSON *r = cJSON_GetObjectItem(res, "result");
	int ok = cJSON_IsString(r) ? !strcmp(r->valuestring, "ok") : cJSON_IsArray(r) || cJSON_IsObject(r);
	fprintf(stderr, ok ? "miot: bind reported\n" : "miot: _otc.info with bindkey not acknowledged\n");
	if (ok && !access("/run/lx06/ble-joining", F_OK)) {
		int fd = open("/run/lx06/ble-bound", O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
		if (fd >= 0) close(fd);
	}
	if (ok) minareg_want();
}

static void on_ubus(void *ctx, struct mina_req *r, const char *path, const char *method, cJSON *msg);

/* what the mina registration reports: sn (aivs identity), did, wlan0 MAC (upper case), router BSSID */
struct devinfo { char sn[64], did[32], mac[32], bssid[24]; };

static void devinfo_load(const struct config *cfg, struct devinfo *d)
{
	memset(d, 0, sizeof *d);
	struct config *a = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	struct config *o = config_load(config_get(cfg, "ot.identity", "/data/lx06/ot.id"));
	snprintf(d->sn, sizeof d->sn, "%s", config_get(a, "sn", ""));
	snprintf(d->did, sizeof d->did, "%s", config_get(o, "did", ""));
	config_free(a);
	config_free(o);
	FILE *f = fopen("/sys/class/net/wlan0/address", "r");
	if (f) {
		if (fgets(d->mac, sizeof d->mac, f)) d->mac[strcspn(d->mac, "\n")] = 0;
		fclose(f);
	}
	for (char *p = d->mac; *p; p++)
		if (*p >= 'a' && *p <= 'f') *p -= 32;
	char line[128];
	if ((f = popen("wpa_cli -i wlan0 status 2>/dev/null", "r"))) {
		while (fgets(line, sizeof line, f))
			if (!strncmp(line, "bssid=", 6)) {
				line[strcspn(line, "\n")] = 0;
				if (strlen(line + 6) < sizeof d->bssid) strcpy(d->bssid, line + 6);
			}
		pclose(f);
	}
}

static int minareg_now(const struct config *cfg, const char *uid)
{
	struct devinfo d;
	devinfo_load(cfg, &d);
	struct minareg_dev dev = { .sn = d.sn, .mac = d.mac, .did = d.did, .bssid = d.bssid };
	return minareg_run(cfg, uid, &dev, NULL);
}

static void minareg_tick(void)
{
	if (g.minareg.pid > 0) {
		int st;
		pid_t r = waitpid(g.minareg.pid, &st, WNOHANG);
		if (r == 0) return;
		g.minareg.pid = 0;
		if (r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
			int fd = open(MINA_BOUND_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			if (fd >= 0) {
				if (write(fd, g.minareg.key, strlen(g.minareg.key)) < 0) {}
				close(fd);
			}
			g.minareg.wanted = 0;
			g.minareg.reload = 1;
		} else if (++g.minareg.tries >= MINAREG_TRIES) {
			fprintf(stderr, "miot: mina registration failed %d times, giving up until the next bind\n",
				g.minareg.tries);
			g.minareg.wanted = 0;
		} else {
			g.minareg.retry_at = now_ms() + MINAREG_RETRY_MS;
		}
	}
	if (g.minareg.reload) {	/* app requests over the old channel finish first */
		for (struct down *d = g.downs; d; d = d->next)
			if (d->mreq) return;
		struct mina_cb mcb = { .ubus = on_ubus };
		mina_free(g.mina);
		g.mina = mina_new(g.cfg, &mcb);
		g.minareg.reload = 0;
		fprintf(stderr, "miot: mina channel restarted with the new identity\n");
	}
	if (!g.minareg.wanted || now_ms() < g.minareg.retry_at || !cloud_online(g.cloud)) return;
	pid_t pid = fork();
	if (pid == 0) {
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		_exit(minareg_now(g.cfg, g.minareg.uid) ? 1 : 0);
	}
	if (pid < 0) { g.minareg.retry_at = now_ms() + MINAREG_RETRY_MS; return; }
	g.minareg.pid = pid;
	g.minareg.retry_at = now_ms() + MINAREG_RETRY_MS;
	fprintf(stderr, "miot: registering a mina identity for the new owner\n");
}

/* uid, bindkey and config_type from provisioning go into _otc.info (as the stock client) */
static int add_bind(cJSON *p)
{
	struct stat st;
	FILE *f = fopen(BIND_FILE, "r");
	if (!f) return 0;
	if (fstat(fileno(f), &st)) { fclose(f); return 0; }
	char buf[1024];
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	cJSON *b = cJSON_Parse(buf);
	const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(b, "bind_key"));
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(b, "config_type"));
	const cJSON *uid = cJSON_GetObjectItem(b, "uid");
	int has = key && *key && bind_fresh(b, st.st_mtime, time(NULL));
	if (has) {
		double u = cJSON_IsNumber(uid) ? uid->valuedouble : cJSON_IsString(uid) ? atof(uid->valuestring) : 0;
		if (u > 0) cJSON_AddNumberToObject(p, "uid", u);
		cJSON_AddStringToObject(p, "bindkey", key);
		if (type && *type) cJSON_AddStringToObject(p, "config_type", type);
	}
	cJSON_Delete(b);
	if (!has) unlink(BIND_FILE);
	return has;
}

/* "ap": the router as wpa_supplicant sees it, rssi from /proc/net/wireless */
static void add_ap(cJSON *info)
{
	char line[256], ssid[4 * 32 + 1] = "", bssid[24] = ""; /* wpa_cli may escape each SSID byte as \xNN */
	int freq = 0, rssi = 0;
	FILE *f = popen("wpa_cli -i wlan0 status 2>/dev/null", "r");
	if (f) {
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\n")] = 0;
			if (!strncmp(line, "ssid=", 5) && strlen(line + 5) < sizeof ssid) strcpy(ssid, line + 5);
			else if (!strncmp(line, "bssid=", 6) && strlen(line + 6) < sizeof bssid) strcpy(bssid, line + 6);
			else if (!strncmp(line, "freq=", 5)) freq = atoi(line + 5);
		}
		pclose(f);
	}
	if ((f = fopen("/proc/net/wireless", "r"))) {
		float lvl;
		while (fgets(line, sizeof line, f))
			if (sscanf(line, " wlan0: %*d %*f %f", &lvl) == 1) rssi = (int)lvl;
		fclose(f);
	}
	cJSON *ap = cJSON_AddObjectToObject(info, "ap");
	cJSON_AddStringToObject(ap, "ssid", ssid);
	cJSON_AddStringToObject(ap, "bssid", bssid);
	cJSON_AddNumberToObject(ap, "rssi", rssi);
	cJSON_AddNumberToObject(ap, "freq", freq);
}

static void add_gw(cJSON *netif)
{
	FILE *f = fopen("/proc/net/route", "r");
	char line[256], gw[INET_ADDRSTRLEN] = "";
	if (f) {
		while (fgets(line, sizeof line, f)) {
			char ifn[32];
			unsigned dst, g;
			if (sscanf(line, "%31s %x %x", ifn, &dst, &g) == 3 && !strcmp(ifn, "wlan0") && dst == 0) {
				struct in_addr a = { .s_addr = g };
				inet_ntop(AF_INET, &a, gw, sizeof gw);
				break;
			}
		}
		fclose(f);
	}
	cJSON_AddStringToObject(netif, "gw", gw);
}

static void on_online(void *ctx)
{
	(void)ctx;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "props");
	cJSON_AddItemToObject(m, "params", device_props(g.dev));
	up_send(m, -1, NULL, NULL);
	cJSON_Delete(m);

	struct config *id = config_load(config_get(g.cfg, "ot.identity", "/data/lx06/ot.id"));
	m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "_otc.info");
	cJSON *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddNumberToObject(p, "life", (double)((now_ms() - g.started) / 1000));
	cJSON_AddStringToObject(p, "model", cloud_model(g.cloud));
	const char *lan_token = config_get(id, "token", "");	/* LAN miIO token, if known */
	if (*lan_token) cJSON_AddStringToObject(p, "token", lan_token);
	cJSON_AddNumberToObject(p, "ipflag", 1);
	cJSON_AddStringToObject(p, "miio_ver", "0.1.0");
	cJSON_AddStringToObject(p, "fw_ver", config_get(g.cfg, "miot.fw_ver", "1.94.13"));
	cJSON_AddStringToObject(p, "hw_ver", "Linux");
	cJSON_AddStringToObject(p, "miio_client_ver", "4.3.9");
	add_netif(p);
	add_gw(cJSON_GetObjectItem(p, "netif"));
	add_ap(p);
	int bind = add_bind(p);
	up_send(m, -1, NULL, bind ? bind_done : NULL);
	cJSON_Delete(m);
	config_free(id);

	broadcast("cloud_online");
	g.renew_at = 0;
	renew_check();
}

static void on_offline(void *ctx)
{
	(void)ctx;
	/* requests in flight are lost with the session */
	while (g.ups) {
		struct up *u = g.ups;
		g.ups = u->next;
		if (u->internal) {
			cJSON *e = cJSON_Parse("{\"error\":{\"code\":-30013,\"message\":\"offline.\"}}");
			u->internal(e);
			cJSON_Delete(e);
		} else if (u->fd >= 0 && u->client_id) {
			send_error(u->fd, u->client_id, -30013, "offline.");
		}
		up_free(u);
	}
	while (g.downs) {	/* answers to requests of the old session can no longer be delivered */
		struct down *d = g.downs;
		g.downs = d->next;
		for (struct fwd *f = g.fwds; f; f = f->next)
			if (f->d == d) f->d = NULL;
		cJSON_Delete(d->id);
		cJSON_Delete(d->results);
		free(d);
	}
	g.renewing = 0;
	broadcast("cloud_offline");
}

/* ---- downstream: requests from the cloud ---- */

static void reply_cloud(unsigned seq, const cJSON *id, cJSON *result, cJSON *error)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
	if (error) cJSON_AddItemToObject(r, "error", error);
	else cJSON_AddItemToObject(r, "result", result ? result : cJSON_CreateString("ok"));
	char *s = cJSON_PrintUnformatted(r);
	if (s) cloud_reply(g.cloud, seq, s);
	free(s);
	cJSON_Delete(r);
}

static cJSON *mk_error(int code, const char *msg)
{
	cJSON *e = cJSON_CreateObject();
	cJSON_AddNumberToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", msg);
	return e;
}

/* where a request came from: the cloud (seq) or a local client (fd) */
struct origin { int local, fd; unsigned seq; const cJSON *id; };

static struct down *down_open(const struct origin *o, int split)
{
	struct down *d = calloc(1, sizeof *d);
	if (!d) return NULL;
	d->seq = o->seq;
	d->local = o->local;
	d->lfd = o->local ? o->fd : -1;
	d->id = cJSON_Duplicate(o->id, 1);
	d->split = split;
	d->expire = now_ms() + FWD_TIMEOUT_MS;
	d->next = g.downs;
	g.downs = d;
	return d;
}

static struct down *down_new(unsigned seq, const cJSON *id, int split)
{
	struct origin o = { .seq = seq, .id = id };
	return down_open(&o, split);
}

static void down_reply(struct down *d, cJSON *result, cJSON *error)
{
	if (!d->local) { reply_cloud(d->seq, d->id, result, error); return; }
	cJSON *r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "id", cJSON_Duplicate(d->id, 1));
	if (error) cJSON_AddItemToObject(r, "error", error);
	else cJSON_AddItemToObject(r, "result", result ? result : cJSON_CreateString("ok"));
	if (d->lfd >= 0) send_json(d->lfd, r);
	cJSON_Delete(r);
}

/* answer a whole (not split) request: the cloud's, a local client's, or an app's over mina (result = the
 * ubus reply) */
static void down_answer(struct down *d, cJSON *result, cJSON *error)
{
	if (d->mreq) {
		if (error) { cJSON_Delete(error); cJSON_Delete(result); mina_respond(g.mina, d->mreq, 900, NULL); }
		else mina_respond(g.mina, d->mreq, 0, result);
		d->mreq = NULL;
	} else {
		down_reply(d, result, error);
	}
}

static void down_finish(struct down *d)
{
	if (d->mreq) down_answer(d, NULL, mk_error(E_TIMEOUT, "gone"));
	if (d->split) down_reply(d, cJSON_Duplicate(d->results, 1), NULL);
	for (struct down **p = &g.downs; *p; p = &(*p)->next)
		if (*p == d) { *p = d->next; break; }
	for (struct fwd *f = g.fwds; f; f = f->next)
		if (f->d == d) f->d = NULL;
	cJSON_Delete(d->id);
	cJSON_Delete(d->results);
	free(d);
}

static struct fwd *fwd_send(struct down *d, int fd, const char *method, cJSON *params)
{
	struct fwd *f = calloc(1, sizeof *f);
	if (!f) { cJSON_Delete(params); return NULL; }
	f->local_id = g.next_local_id++;
	f->d = d;
	f->fd = fd;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", (double)f->local_id);
	cJSON_AddStringToObject(m, "method", method);
	cJSON_AddItemToObject(m, "params", params);
	if (d->split) f->items = cJSON_Duplicate(params, 1);
	send_json(fd, m);
	cJSON_Delete(m);
	f->next = g.fwds;
	g.fwds = f;
	d->outstanding++;
	return f;
}

static cJSON *item_result(const cJSON *item, int code, cJSON *value)
{
	cJSON *r = cJSON_CreateObject();
	cJSON *did = cJSON_GetObjectItem(item, "did");
	cJSON_AddItemToObject(r, "did", did ? cJSON_Duplicate(did, 1) : cJSON_CreateString(""));
	cJSON_AddNumberToObject(r, "siid", cJSON_GetNumberValue(cJSON_GetObjectItem(item, "siid")));
	cJSON_AddNumberToObject(r, "piid", cJSON_GetNumberValue(cJSON_GetObjectItem(item, "piid")));
	cJSON_AddNumberToObject(r, "code", code);
	if (value) cJSON_AddItemToObject(r, "value", value);
	return r;
}

static const char *did_str(const cJSON *item, char *buf, size_t n)
{
	cJSON *did = cJSON_GetObjectItem(item, "did");
	if (cJSON_IsString(did)) return did->valuestring;
	if (cJSON_IsNumber(did)) { snprintf(buf, n, "%.0f", did->valuedouble); return buf; }
	return "";
}

static void nightmode_check(void);
static void nightmode_set_changed(void);
static void settings_changed(void);

static int is_self(const char *did)	/* local callers may leave the speaker's did out */
{
	return !*did || !strcmp(did, cloud_did(g.cloud));
}

static void handle_props(struct down *d, const char *method, cJSON *params)
{
	int set = !strcmp(method, "set_properties"), n = cJSON_GetArraySize(params);
	d->results = cJSON_CreateArray();
	int owner[256];
	if (n > 256) n = 256;
	for (int i = 0; i < n; i++) {
		cJSON *it = cJSON_GetArrayItem(params, i);
		char b[32];
		const char *did = did_str(it, b, sizeof b);
		int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(it, "siid"));
		int piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(it, "piid"));
		owner[i] = -1;
		if (is_self(did) && device_native(siid, piid)) {
			cJSON *v = NULL;
			int code = set ? device_set(g.dev, siid, piid, cJSON_GetObjectItem(it, "value"))
				       : device_get(g.dev, siid, piid, &v);
			cJSON_AddItemToArray(d->results, item_result(it, code, v));
			if (set && !code && d->local) notify_changed(siid, piid);	/* the cloud did not ask */
			if (set && !code && siid == 2 && piid <= 2) volume_event(!d->local);
			if (set && !code && (siid == 7 || siid == 9)) nightmode_set_changed();
			continue;
		}
		owner[i] = is_self(did) ? owner_by_siid(siid) : owner_by_did(did);
		cJSON_AddItemToArray(d->results, item_result(it, E_UNSUPPORTED, NULL));
	}
	/* one forwarded part per owner, items in request order */
	for (int i = 0; i < n; i++) {
		if (owner[i] < 0) continue;
		int fd = owner[i];
		cJSON *part = cJSON_CreateArray();
		int slots[MAX_PATTERNS], ns = 0;
		for (int k = i; k < n && ns < MAX_PATTERNS; k++)
			if (owner[k] == fd) {
				cJSON_AddItemToArray(part, cJSON_Duplicate(cJSON_GetArrayItem(params, k), 1));
				slots[ns++] = k;
				owner[k] = -1;
			}
		struct fwd *f = fwd_send(d, fd, method, part);
		if (f) { memcpy(f->slots, slots, sizeof slots[0] * (size_t)ns); f->nslots = ns; }
	}
	if (!d->outstanding) down_finish(d);
}

/* get/set_properties, action and claimed methods, from the cloud or a local client: to their owners */
static void dispatch(const struct origin *o, const char *method, cJSON *params)
{
	struct down *d;
	if ((!strcmp(method, "get_properties") || !strcmp(method, "set_properties")) && cJSON_IsArray(params)) {
		if ((d = down_open(o, 1))) handle_props(d, method, params);
		return;
	}
	int fd = owner_by_method(method);
	if (fd < 0 && !strcmp(method, "action") && cJSON_IsObject(params)) {
		char b[32];
		const char *did = did_str(params, b, sizeof b);
		int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "siid"));
		int aiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "aiid"));
		fd = is_self(did) ? owner_by_action(siid, aiid) : owner_by_did(did);
		if (fd < 0) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddNumberToObject(r, "code", E_UNSUPPORTED);
			cJSON_AddArrayToObject(r, "out");
			if ((d = down_open(o, 0))) { down_answer(d, r, NULL); down_finish(d); }
			else cJSON_Delete(r);
			return;
		}
	}
	if (!(d = down_open(o, 0))) return;
	if (fd < 0) {
		down_answer(d, NULL, mk_error(-32601, "method not supported"));
		down_finish(d);
		return;
	}
	fwd_send(d, fd, method, params ? cJSON_Duplicate(params, 1) : cJSON_CreateObject());
}

static void handle_cloud_request(unsigned seq, cJSON *msg)
{
	cJSON *id = cJSON_GetObjectItem(msg, "id");
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "method"));
	cJSON *params = cJSON_GetObjectItem(msg, "params");
	if (!id || !method) return;
	if (!strncmp(method, "_local.", 7)) {
		reply_cloud(seq, id, NULL, mk_error(-32601, "local method"));
		return;
	}
	char *ps = params ? cJSON_PrintUnformatted(params) : NULL;
	fprintf(stderr, "miot: <- %s %.120s\n", method, ps ? ps : "");
	free(ps);
	if (!strcmp(method, "miIO.dyna_params")) {
		cJSON *k = cJSON_GetObjectItem(params, "keepalive_interval");
		if (cJSON_IsNumber(k)) cloud_set_keepalive(g.cloud, (int)k->valuedouble);
		cJSON *r = cJSON_CreateArray();
		cJSON_AddItemToArray(r, cJSON_CreateString("ok"));
		reply_cloud(seq, id, r, NULL);
		return;
	}
	if (!strcmp(method, "miIO.info")) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "model", cloud_model(g.cloud));
		cJSON_AddStringToObject(r, "fw_ver", config_get(g.cfg, "miot.fw_ver", "1.94.13"));
		cJSON_AddStringToObject(r, "hw_ver", "Linux");
		cJSON_AddNumberToObject(r, "life", (double)((now_ms() - g.started) / 1000));
		add_netif(r);
		reply_cloud(seq, id, r, NULL);
		return;
	}
	if (!strcmp(method, "get_device_list")) {
		reply_cloud(seq, id, devlist_all(g.subdevices, cloud_did(g.cloud), cloud_model(g.cloud),
						 cloud_online(g.cloud)), NULL);
		return;
	}
	if (!strcmp(method, "miIO.get_sub_devices")) {
		reply_cloud(seq, id, devlist_sub_devices(g.subdevices, params), NULL);
		return;
	}
	if (!strcmp(method, "miIO.get_subdev_list")) {
		reply_cloud(seq, id, devlist_subdev_list(g.subdevices, params), NULL);
		return;
	}
	if (!strcmp(method, "miIO.check_subdev_list")) {
		cJSON *r = devlist_check(g.subdevices, id, params);
		if (!r) reply_cloud(seq, id, NULL, mk_error(-5001, "Invalid Request"));
		else reply_cloud(seq, id, r, NULL);
		return;
	}
	if (!strcmp(method, "get_prop")) {
		reply_cloud(seq, id, device_get_prop(g.dev, params), NULL);
		return;
	}
	if (!strncmp(method, "set_", 4) && owner_by_method(method) < 0) {
		cJSON *changed = NULL;
		int rc = device_set_legacy(g.dev, method, params, &changed);
		if (rc != -1) {
			if (rc) {
				reply_cloud(seq, id, NULL, mk_error(-5001, "invalid parameter"));
			} else {
				cJSON *ok = cJSON_CreateArray();
				cJSON_AddItemToArray(ok, cJSON_CreateString("ok"));
				reply_cloud(seq, id, ok, NULL);
				if (cJSON_GetObjectItem(changed, "speaker_SpeakerVolume")) volume_event(1);
				if (cJSON_GetObjectItem(changed, "IntelligentSpeaker_SleepMode") ||
				    cJSON_GetObjectItem(changed, "NoDisturb_NoDisturbSwitch") ||
				    cJSON_GetObjectItem(changed, "NoDisturb_EnableTimePeriod"))
					nightmode_set_changed();
				cJSON *m = cJSON_CreateObject();	/* as the stock helper: report the new value */
				cJSON_AddStringToObject(m, "method", "props");
				cJSON_AddItemToObject(m, "params", changed);
				changed = NULL;
				mirror("props", cJSON_GetObjectItem(m, "params"), -1, "miot");
				up_send(m, -1, NULL, NULL);
				cJSON_Delete(m);
			}
			cJSON_Delete(changed);
			return;
		}
	}
	struct origin o = { .seq = seq, .id = id };
	dispatch(&o, method, params);
}

static void on_message(void *ctx, unsigned seq, const char *json)
{
	(void)ctx;
	cJSON *m = cJSON_Parse(json);
	if (!m) { fprintf(stderr, "miot: unparsable message from the cloud\n"); return; }
	if (cJSON_GetObjectItem(m, "method")) handle_cloud_request(seq, m);
	else up_reply(m);
	cJSON_Delete(m);
}

/* a client answered a forwarded request */
static void fwd_reply(int fd, cJSON *msg)
{
	cJSON *id = cJSON_GetObjectItem(msg, "id");
	if (!cJSON_IsNumber(id)) return;
	for (struct fwd **p = &g.fwds; *p; p = &(*p)->next) {
		struct fwd *f = *p;
		if (f->local_id != (long long)id->valuedouble || f->fd != fd) continue;
		*p = f->next;
		struct down *d = f->d;
		if (d && !d->split) {
			cJSON *err = cJSON_GetObjectItem(msg, "error");
			down_answer(d, err ? NULL : cJSON_Duplicate(cJSON_GetObjectItem(msg, "result"), 1),
				    err ? cJSON_Duplicate(err, 1) : NULL);
			down_finish(d);
		} else if (d) {
			cJSON *res = cJSON_GetObjectItem(msg, "result");
			for (int k = 0; k < f->nslots; k++) {
				cJSON *r = cJSON_GetArrayItem(res, k);
				cJSON_ReplaceItemInArray(d->results, f->slots[k],
							 cJSON_IsObject(r) ? cJSON_Duplicate(r, 1)
									   : item_result(cJSON_GetArrayItem(f->items, k), E_UNSUPPORTED, NULL));
			}
			if (--d->outstanding == 0) down_finish(d);
		}
		cJSON_Delete(f->items);
		free(f);
		return;
	}
}

/* ---- app requests over the mina channel (the stock ubus objects the apps call) ---- */

static void send_props(const char *name, cJSON *value)	/* legacy property report, as after set_* */
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "props");
	cJSON_AddItemToObject(cJSON_AddObjectToObject(m, "params"), name, value);
	mirror("props", cJSON_GetObjectItem(m, "params"), -1, "miot");
	if (cloud_online(g.cloud)) up_send(m, -1, NULL, NULL);
	cJSON_Delete(m);
}

/* shared state for the LED hooks (light=night dims the ring) */
static void write_nightstate(const cJSON *nm)
{
	const char *path = config_get(g.cfg, "miot.nightmode_file", "/run/lx06/nightmode.state");
	char tmp[320];
	snprintf(tmp, sizeof tmp, "%s.new", path);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "sleep_mode=%s\ncurrent_total=%s\ncurrent_light=%s\ncurrent_volume=%s\nvolume_now=%.0f\n",
		cJSON_GetStringValue(cJSON_GetObjectItem(nm, "sleep_mode")),
		cJSON_GetStringValue(cJSON_GetObjectItem(nm, "current_total")),
		cJSON_GetStringValue(cJSON_GetObjectItem(nm, "current_light")),
		cJSON_GetStringValue(cJSON_GetObjectItem(nm, "current_volume")),
		cJSON_GetNumberValue(cJSON_GetObjectItem(nm, "volume_now")));
	if (fclose(f) || rename(tmp, path)) remove(tmp);
}

static void settings_changed(void)	/* tell the local services the config and effective night state */
{
	cJSON *nm = device_nightmode_full(g.dev);
	write_nightstate(nm);
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "method", "local.nightmode");
	cJSON_AddItemToObject(j, "params", nm);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0) send_json(g.cl[i].fd, j);
	cJSON_Delete(j);
}

static void nightmode_check(void)
{
	int ch = device_tick(g.dev, time(NULL));
	if (!ch) return;
	settings_changed();
	if (ch & 4) volume_event(0);
}

/* a setting was changed explicitly: recompute and always publish the resulting state */
static void nightmode_set_changed(void)
{
	int ch = device_tick(g.dev, time(NULL));
	settings_changed();
	if (ch & 4) volume_event(0);
}

/* ---- physical ADC keys (volume up/down, play toggle, microphone mute) ---- */

static void key_broadcast(const char *method)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "method", method);
	cJSON_AddObjectToObject(j, "params");
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0) send_json(g.cl[i].fd, j);
	cJSON_Delete(j);
}

static void key_volume_step(int dir)
{
	int v = device_volume(g.dev);
	if (v < 6) v = 6;
	v += dir * 3;
	if (v < 6) v = 6;
	if (v > 100) v = 100;
	if (v == device_volume(g.dev)) return;
	cJSON *nv = cJSON_CreateNumber(v);
	int rc = device_set(g.dev, 2, 1, nv);
	cJSON_Delete(nv);
	if (rc) return;
	notify_changed(2, 1);
	volume_event(1);	/* assistant plays the stock volume tone, as on an app change */
	send_props("speaker_SpeakerVolume", cJSON_CreateNumber(device_volume(g.dev)));
}

static const char *key_name(int key)
{
	switch (key) {
	case LX_KEY_VOLUP: return "volup";
	case LX_KEY_VOLDOWN: return "voldown";
	case LX_KEY_PLAY: return "play";
	case LX_KEY_MUTE: return "mute";
	default: return "unknown";
	}
}

static void key_handle(const struct key_event *ev)
{
	if (!ev->key) {
		if (ev->pressed) fprintf(stderr, "miot: key unknown code=%u\n", ev->code);
		return;
	}
	if (ev->pressed) fprintf(stderr, "miot: key %s\n", key_name(ev->key));
	cJSON *report = cJSON_CreateObject();
	cJSON_AddStringToObject(report, "key", key_name(ev->key));
	cJSON_AddBoolToObject(report, "pressed", ev->pressed);
	mirror("local.key", report, -1, "miot");
	cJSON_Delete(report);
	if (ev->key == LX_KEY_VOLUP || ev->key == LX_KEY_VOLDOWN) {
		int dir = ev->key == LX_KEY_VOLUP ? 1 : -1;
		if (ev->pressed) {
			g.vol_dir = dir;
			g.vol_next_ms = now_ms() + 600;	/* stock hold delay */
			key_volume_step(dir);
		} else if (g.vol_dir == dir) {
			g.vol_dir = 0;
		}
	} else if (ev->key == LX_KEY_PLAY) {	/* toggle on release; held 3 s: provisioning (stock touchpad) */
		if (ev->pressed) {
			g.play_down_ms = now_ms();
			g.play_held = 0;
		} else if (g.play_down_ms) {
			if (!g.play_held) key_broadcast("local.play_toggle");
			g.play_down_ms = 0;
		}
	} else if (ev->pressed && ev->key == LX_KEY_MUTE) {
		key_broadcast("local.mic_toggle");
	}
}

static void keys_poll_events(void)
{
	if (g.keys_fd < 0) return;
	struct key_event ev[16];
	for (;;) {
		int n = keys_read(g.keys_fd, ev, 16);
		if (n < 0) {
			fprintf(stderr, "miot: key input lost\n");
			close(g.keys_fd);
			g.keys_fd = -1;
			g.keys_retry_ms = now_ms() + 5000;
			g.vol_dir = 0;
			g.play_down_ms = 0;
			return;
		}
		for (int i = 0; i < n; i++) key_handle(&ev[i]);
		if (n < 16) return;
	}
}

#define PLAY_HOLD_MS 3000

static void start_provisioning(void)
{
	fprintf(stderr, "miot: play key held, Wi-Fi provisioning\n");
	pid_t pid = fork();
	if (pid == 0) {	/* detached: provisioning restarts lx06-miot at the end */
		if (fork() == 0) {
			setsid();
			execl("/etc/init.d/S45wifi", "S45wifi", "oobe", "key", (char *)NULL);
		}
		_exit(0);
	}
	if (pid > 0) waitpid(pid, NULL, 0);
}

static void keys_tick(void)
{
	long long now = now_ms();
	if (g.keys_fd < 0 && now >= g.keys_retry_ms) {
		g.keys_fd = keys_open(config_get(g.cfg, "miot.keys_device", "auto"));
		if (g.keys_fd >= 0) fprintf(stderr, "miot: adc keys ready\n");
		else g.keys_retry_ms = now + 5000;
	}
	if (g.play_down_ms && !g.play_held && now - g.play_down_ms >= PLAY_HOLD_MS) {
		g.play_held = 1;
		start_provisioning();
	}
	if (g.keys_fd >= 0 && g.vol_dir && now >= g.vol_next_ms) {
		key_volume_step(g.vol_dir);
		g.vol_next_ms = now_ms() + 100;	/* stock hold repeat */
	}
}

static cJSON *ubus_ok(cJSON *info)	/* {"code":0[,"info":"<JSON text>"]}, as the stock objects answer */
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "code", 0);
	if (info) {
		char *s = cJSON_PrintUnformatted(info);
		cJSON_AddStringToObject(r, "info", s ? s : "{}");
		free(s);
		cJSON_Delete(info);
	}
	return r;
}

/* A registered renderer or A2DP service always takes precedence. With no service the
 * app can still load the page. Do not turn on the BLE gateway for classic audio. */
static cJSON *offline_status(const char *method, const cJSON *params)
{
	if (!strcmp(method, "ubus.mediaplayer.get_dlna_status")) {
		cJSON *r = ubus_ok(NULL);
		cJSON_AddNumberToObject(r, "info", 0); /* mediaplayer uses an integer directly */
		return r;
	}
	if (strcmp(method, "ubus.mibt.status")) return NULL;
	cJSON *mode = cJSON_GetObjectItem(params, "btmode");
	if (mode && (!cJSON_IsString(mode) || strcmp(mode->valuestring, "classic"))) return NULL;
	cJSON *serial = NULL;
	device_get(g.dev, 1, 5, &serial);
	const char *sn = cJSON_GetStringValue(serial);
	char name[32];
	snprintf(name, sizeof name, "小爱音箱-%s", sn && strlen(sn) >= 4 ? sn + strlen(sn) - 4 : "LX06");
	cJSON_Delete(serial);
	cJSON *info = cJSON_CreateObject();
	cJSON_AddNumberToObject(info, "role", 2);
	cJSON_AddNumberToObject(info, "operation_state", 0);
	cJSON_AddNumberToObject(info, "operation_result", 0);
	cJSON_AddStringToObject(info, "mesh_is_support", "true");
	cJSON_AddNumberToObject(info, "playing", 0);
	cJSON_AddStringToObject(info, "enable", "false");
	cJSON_AddNumberToObject(info, "connect", 0);
	cJSON_AddNumberToObject(info, "discover", 0);
	cJSON_AddStringToObject(info, "btname", config_get(g.cfg, "mibt.name", name));
	cJSON_AddArrayToObject(info, "devices_list");
	return ubus_ok(info);
}

static void on_ubus(void *ctx, struct mina_req *r, const char *path, const char *method, cJSON *msg)
{
	(void)ctx;
	char name[160];
	snprintf(name, sizeof name, "ubus.%s.%s", path, method);
	/* Stock mediaplayer also exposes the alarm volume directly. Never let an
	 * alarm slider fall through to the master setter, even if alarm is down. */
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "type"));
	if (!strcmp(path, "mediaplayer") && !strcmp(method, "get_alarm_volume"))
		strcpy(name, "ubus.alarm.alarm_get_volume");
	if (!strcmp(path, "mediaplayer") && !strcmp(method, "player_set_volume") && type && !strcmp(type, "alarm")) {
		strcpy(name, "ubus.alarm.alarm_set_volume");
		path = "alarm";
	}
	int master = !strcmp(path, "mediaplayer") && !strcmp(method, "player_set_volume");
	int night = !strcmp(path, "nightmode") && (!strcmp(method, "status") || !strcmp(method, "set") || !strcmp(method, "sleep_mode"));
	int fd = master || night ? -1 : owner_by_method(name);
	if (fd >= 0) {	/* a local service implements it */
		struct down *d = down_new(0, NULL, 0);
		if (!d) { mina_respond(g.mina, r, 900, NULL); cJSON_Delete(msg); return; }
		d->mreq = r;
		fwd_send(d, fd, name, msg);
		return;
	}
	cJSON *res = NULL;
	if (master) {
		cJSON *v = cJSON_GetObjectItem(msg, "volume");
		if (device_set(g.dev, 2, 1, v) == 0) {
			res = ubus_ok(NULL);
			notify_changed(2, 1);
			volume_event(1);
			send_props("speaker_SpeakerVolume", cJSON_CreateNumber(device_volume(g.dev)));
		}
	} else if (!strcmp(path, "mediaplayer") && !strcmp(method, "player_get_play_status")) {
		/* assistant registers ubus.mediaplayer.player_get_play_status; without it there is no real status */
	} else if (!strcmp(path, "nightmode") && !strcmp(method, "status")) {
		res = ubus_ok(device_nightmode(g.dev));
	} else if (!strcmp(path, "nightmode") && !strcmp(method, "sleep_mode")) {
		if (device_sleep_mode(g.dev, cJSON_GetStringValue(cJSON_GetObjectItem(msg, "value"))) == 0) {
			res = ubus_ok(NULL);
			send_props("IntelligentSpeaker_SleepMode", cJSON_CreateBool(device_sleep(g.dev)));
			nightmode_set_changed();
		}
	} else if (!strcmp(path, "nightmode") && !strcmp(method, "set")) {
		if (device_nightmode_set(g.dev, msg) == 0) {
			res = ubus_ok(NULL);
			nightmode_set_changed();
		}
	}
	if (!res) res = offline_status(name, msg);
	if (res) mina_respond(g.mina, r, 0, res);
	else {
		fprintf(stderr, "miot: ubus %s.%s not handled\n", path, method);
		mina_respond(g.mina, r, 900, NULL);
	}
	cJSON_Delete(msg);
}

/* ---- local bus ---- */

static int client_register(struct client *c, const cJSON *p)
{
	const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(p, "name"));
	if (name) snprintf(c->name, sizeof c->name, "%s", name);
	const cJSON *x;
	int additions = 0;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "dids")) {
		if (!cJSON_IsString(x)) continue;
		for (int i = 0; i < MAX_CLIENTS; i++)
			for (int k = 0; k < g.cl[i].ndids; k++)
				if (!strcmp(g.cl[i].dids[k], x->valuestring) && &g.cl[i] != c) return -1;
		if (c->ndids + ++additions > MAX_PATTERNS) return -1;
	}
	/* Check the whole claim before changing ownership: a rejected registration
	 * must not leave a valid prefix of its DID list behind. */
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "dids"))
		if (cJSON_IsString(x)) c->dids[c->ndids++] = strdup(x->valuestring);
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "methods"))
		if (cJSON_IsString(x) && c->nmethods < MAX_PATTERNS) c->methods[c->nmethods++] = strdup(x->valuestring);
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "actions"))
		if (cJSON_IsString(x) && c->nactions < MAX_PATTERNS) c->actions[c->nactions++] = strdup(x->valuestring);
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "siids"))
		if (cJSON_IsNumber(x) && x->valuedouble >= 1 && x->valuedouble <= 31) c->siids |= 1u << (int)x->valuedouble;
	fprintf(stderr, "miot: %s registered (%d methods, %d dids, %d actions, siids 0x%x)\n", c->name, c->nmethods,
		c->ndids, c->nactions, c->siids);
	return 0;
}

/* The stock helper uses a local request, immediate ACK and later notification.
 * Keep the original request id and both endpoints until the last message. */
static void scan_end(const char *failure)
{
	if (failure) send_error(g.scan.requester, g.scan.original, E_TIMEOUT, failure);
	cJSON_Delete(g.scan.original);
	memset(&g.scan, 0, sizeof g.scan);
}

static void scan_request(int fd, const cJSON *id, const char *method, const cJSON *params)
{
	int gw = owner_by_method(method);
	if (!id) return;
	if (gw < 0 || gw == fd) { send_error(fd, id, -32601, "no gateway"); return; }
	if (g.scan.deadline) { send_error(fd, id, -32001, "scan busy"); return; }
	g.scan.requester = fd;
	g.scan.gateway = gw;
	int bind = !strcmp(method, "_local.miot_bind_device");
	g.scan.async = bind || !strcmp(method, "_local.miot_device_scan");
	g.scan.result = bind ? "_local.miot_bind_device_result" : "_local.miot_device_scan_result";
	g.scan.original = cJSON_Duplicate(id, 1);
	g.scan.id = g.next_local_id++;
	/* binding goes through the candidates one by one, up to two minutes each */
	g.scan.deadline = now_ms() + (bind ? 1300000 : 33000);
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "id", g.scan.id);
	cJSON_AddStringToObject(m, "method", method);
	cJSON_AddItemToObject(m, "params", params ? cJSON_Duplicate(params, 1) : cJSON_CreateObject());
	send_json(gw, m);
	cJSON_Delete(m);
}

#define PLACES_MAX (MAX_MSG - 256)

/* the child ended (or the requester left: cancel) */
static void places_end(int cancel)
{
	if (cancel) kill(g.places.pid, SIGKILL);
	while (waitpid(g.places.pid, NULL, 0) < 0 && errno == EINTR) {}
	close(g.places.fd);
	if (!cancel) {
		cJSON *a = NULL;
		if (g.places.buf) { g.places.buf[g.places.len] = 0; a = cJSON_Parse(g.places.buf); }
		if (cJSON_IsArray(a)) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddItemToObject(r, "id", cJSON_Duplicate(g.places.id, 1));
			cJSON_AddItemToObject(r, "result", a);
			send_json(g.places.requester, r);
			cJSON_Delete(r);
		} else {
			cJSON_Delete(a);
			send_error(g.places.requester, g.places.id, -32002, "no answer");
		}
	}
	free(g.places.buf);
	cJSON_Delete(g.places.id);
	memset(&g.places, 0, sizeof g.places);
}

static void places_read(void)
{
	char *b = realloc(g.places.buf, g.places.len + 4097);
	ssize_t n = -1;
	if (b) {
		g.places.buf = b;
		n = read(g.places.fd, b + g.places.len, 4096);
		if (n < 0 && errno == EINTR) return;
	}
	if (n > 0) g.places.len += (size_t)n;
	if (n > 0 && g.places.len > PLACES_MAX) { g.places.len = 0; kill(g.places.pid, SIGKILL); n = 0; }
	if (n <= 0) places_end(0);
}

static void places_request(int fd, const cJSON *id, const cJSON *dids)
{
	char list[2048] = "";
	size_t n = 0;
	const cJSON *d;
	cJSON_ArrayForEach(d, dids) {
		const char *s = cJSON_GetStringValue(d);
		size_t l = s ? strlen(s) : 0;
		if (!l || n + l + 2 > sizeof list || strspn(s, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ._-") != l) {
			send_error(fd, id, -32602, "bad dids");
			return;
		}
		n += (size_t)sprintf(list + n, "%s%s", n ? "," : "", s);
	}
	if (!n) { send_error(fd, id, -32602, "bad dids"); return; }
	if (g.places.pid) { send_error(fd, id, -32001, "busy"); return; }
	if (!net_clock_set()) { send_error(fd, id, -32003, "no network yet"); return; }
	pid_t pid = mina_places_start(g.mina, list, &g.places.fd);
	if (pid < 0) { send_error(fd, id, -32002, "not bound"); return; }
	g.places.pid = pid;
	g.places.requester = fd;
	g.places.id = cJSON_Duplicate(id, 1);
}

static void client_msg(struct client *c, cJSON *m)
{
	cJSON *id = cJSON_GetObjectItem(m, "id");
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *p = cJSON_GetObjectItem(m, "params");
	if (g.scan.deadline && c->fd == g.scan.gateway && cJSON_IsNumber(id) && id->valuedouble == g.scan.id &&
	    (!method || !strcmp(method, g.scan.result))) {
		cJSON_ReplaceItemInObject(m, "id", cJSON_Duplicate(g.scan.original, 1));
		send_json(g.scan.requester, m);
		if (method || !g.scan.async || cJSON_GetObjectItem(m, "error")) scan_end(NULL);
		return;
	}
	if (!method) {
		fwd_reply(c->fd, m);
		return;
	}
	if (!strcmp(method, "_local.miot_device_scan") || !strcmp(method, "_local.mesh_capabilities") ||
	    !strcmp(method, "_local.miot_bind_device")) {
		scan_request(c->fd, id, method, p);
		return;
	}
	if (!strncmp(method, "_local.", 7)) {
		if (id && strcmp(method, "_local.miot_device_scan_result") && strcmp(method, "_local.miot_bind_device_result"))
			send_error(c->fd, id, -32601, "unknown local method");
		return;
	}
	cJSON *r = NULL;
	if (!strcmp(method, "local.register")) {
		if (client_register(c, p)) { send_error(c->fd, id, -4004, "owner conflict"); return; }
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.device_list")) {
		if (c->fd != owner_by_did("*")) { if (id) send_error(c->fd, id, -4004, "forbidden"); return; }
		cJSON *ds = cJSON_GetObjectItem(p, "devices");
		if (cJSON_IsArray(ds)) {
			const cJSON *nd;
			cJSON_ArrayForEach(nd, ds) {
				const char *did = cJSON_GetStringValue(cJSON_GetObjectItem(nd, "did"));
				const cJSON *on = cJSON_GetObjectItem(nd, "online");
				if (!did || !cJSON_IsBool(on)) continue;
				const cJSON *od = NULL, *it;
				cJSON_ArrayForEach(it, g.subdevices) {
					const char *odid = cJSON_GetStringValue(cJSON_GetObjectItem(it, "did"));
					if (odid && !strcmp(odid, did)) { od = it; break; }
				}
				const cJSON *prev = od ? cJSON_GetObjectItem(od, "online") : NULL;
				if (!cJSON_IsBool(prev) || cJSON_IsTrue(prev) != cJSON_IsTrue(on)) {
					cJSON *report = cJSON_CreateObject();
					cJSON_AddStringToObject(report, "did", did);
					cJSON_AddBoolToObject(report, "online", cJSON_IsTrue(on));
					mirror("local.online", report, c->fd, c->name);
					cJSON_Delete(report);
				}
			}
			cJSON_Delete(g.subdevices);
			g.subdevices = cJSON_Duplicate(ds, 1);
		}
		if (!id) return;
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.alarm") || !strcmp(method, "local.ir") || !strcmp(method, "local.bt_media")) {
		int owner = method[6] == 'a' ? owner_by_siid(6) :
			    owner_by_method(method[6] == 'i' ? "miIO.ir_play" : "ubus.mibt.media");
		if (c->fd != owner) { if (id) send_error(c->fd, id, -4004, "forbidden"); return; }
		mirror(method, p, c->fd, c->name);
		if (!id) return;
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.report")) {
		const char *what = cJSON_GetStringValue(cJSON_GetObjectItem(p, "method"));
		if (c->fd != owner_by_did("*") || !what || (strcmp(what, "properties_changed") && strcmp(what, "event_occured"))) {
			if (id) send_error(c->fd, id, -4004, "forbidden");
			return;
		}
		mirror(what, cJSON_GetObjectItem(p, "params"), c->fd, c->name);
		if (!id) return;
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.subscribe")) {
		for (int i = 0; i < c->nevents; i++) free(c->events[i]);
		c->nevents = 0;
		const cJSON *x;
		cJSON_ArrayForEach(x, cJSON_GetObjectItem(p, "events"))
			if (cJSON_IsString(x) && c->nevents < MAX_PATTERNS) c->events[c->nevents++] = strdup(x->valuestring);
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.devices")) {
		r = cJSON_CreateObject();
		cJSON *self = cJSON_AddObjectToObject(r, "self");
		cJSON_AddStringToObject(self, "did", cloud_did(g.cloud));
		cJSON_AddStringToObject(self, "model", cloud_model(g.cloud));
		cJSON_AddStringToObject(self, "cloud", cloud_online(g.cloud) ? "online" : "offline");
		cJSON_AddItemToObject(r, "devices", g.subdevices ? cJSON_Duplicate(g.subdevices, 1) : cJSON_CreateArray());
	} else if (!strcmp(method, "local.places")) {
		if (id) places_request(c->fd, id, cJSON_GetObjectItem(p, "dids"));
		return;
	} else if (!strcmp(method, "local.status")) {
		r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "cloud", cloud_online(g.cloud) ? "online" : "offline");
		cJSON_AddStringToObject(r, "did", cloud_did(g.cloud));
		cJSON_AddStringToObject(r, "model", cloud_model(g.cloud));
	} else if (!strcmp(method, "local.renew_token")) {
		/* the assistant got a 401: the token was revoked early (re-pairing, reset elsewhere), renew now */
		long long now = now_ms();
		if (!g.renewing && (!g.forced_renew_ms || now - g.forced_renew_ms >= 600000)) {
			cJSON *m = cJSON_CreateObject();
			cJSON_AddStringToObject(m, "method", "_sync.voicectrl_start");
			cJSON_AddObjectToObject(m, "params");
			if (cloud_online(g.cloud) && !up_send(m, -1, NULL, renew_done)) {
				g.renewing = 1;
				g.forced_renew_ms = now;
				fprintf(stderr, "miot: aivs token refused, renewing now\n");
			}
			cJSON_Delete(m);
		}
		if (!id) return;
		r = cJSON_CreateString(g.renewing ? "renewing" : "later");
	} else if (!strcmp(method, "local.nightmode_get")) {
		r = device_nightmode_full(g.dev);
	} else if (!strcmp(method, "local.micmute")) {
		cJSON *m = cJSON_GetObjectItem(p, "mute");
		if (c->fd == owner_by_siid(4) && cJSON_IsBool(m)) {
			int muted = cJSON_IsTrue(m);
			fprintf(stderr, "miot: local.micmute=%d\n", muted);
			if (device_micmute(g.dev) != muted) {
				device_micmute_cache(g.dev, muted);
				notify_changed(4, 1);
				send_props("microphone_MicrophoneMute", cJSON_CreateBool(muted));
			}
		}
		if (!id) return;
		r = cJSON_CreateString("ok");
	} else if (!strcmp(method, "local.device_get") || !strcmp(method, "local.device_set")) {
		int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "siid"));
		int piid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "piid"));
		cJSON *v = NULL;
		int code = method[13] == 's' ? device_set(g.dev, siid, piid, cJSON_GetObjectItem(p, "value"))
					     : device_get(g.dev, siid, piid, &v);
		if (!code && method[13] == 's') {
			notify_changed(siid, piid);
			if (siid == 2 && piid <= 2) volume_event(0);
			if (siid == 7 || siid == 9) nightmode_set_changed();
		}
		r = cJSON_CreateObject();
		cJSON_AddNumberToObject(r, "code", code);
		if (v) cJSON_AddItemToObject(r, "value", v);
	} else if (!strcmp(method, "local.catalog")) {
		if (!id) return;
		struct origin o = { .local = 1, .fd = c->fd, .id = id };
		dispatch(&o, method, p);
		return;
	} else if (!strncmp(method, "local.", 6)) {
		if (id) send_error(c->fd, id, -32601, "unknown local method");
		return;
	} else if (!strcmp(method, "get_properties") || !strcmp(method, "set_properties") ||
		   !strcmp(method, "action") || owner_by_method(method) >= 0) {
		if (!id) return;	/* local control always answers */
		struct origin o = { .local = 1, .fd = c->fd, .id = id };
		dispatch(&o, method, p);
		return;
	} else if (!strncmp(method, "ubus.", 5)) {
		if (!id) return;
		r = offline_status(method, p);
		if (!r) { send_error(c->fd, id, -32601, "no ubus service"); return; }
	} else {
		mirror(method, p, c->fd, c->name);
		if (!cloud_online(g.cloud)) { if (id) send_error(c->fd, id, -30013, "offline."); return; }
		cJSON *cid = id ? cJSON_Duplicate(id, 1) : NULL;	/* up_send replaces the id in m */
		if (up_send(m, cid ? c->fd : -1, cid, NULL) && cid) send_error(c->fd, cid, -30013, "offline.");
		cJSON_Delete(cid);
		return;
	}
	if (id) {
		cJSON *out = cJSON_CreateObject();
		cJSON_AddItemToObject(out, "id", cJSON_Duplicate(id, 1));
		cJSON_AddItemToObject(out, "result", r);
		send_json(c->fd, out);
		cJSON_Delete(out);
	} else {
		cJSON_Delete(r);
	}
}

static void client_close(struct client *c)
{
	if (c->fd == owner_by_did("*")) {
		cJSON_Delete(g.subdevices);
		g.subdevices = NULL;
	}
	if (g.places.pid && c->fd == g.places.requester) places_end(1);
	if (g.scan.deadline && c->fd == g.scan.requester) scan_end(NULL);
	if (g.scan.deadline && c->fd == g.scan.gateway) scan_end("gateway disconnected");
	fprintf(stderr, "miot: %s left\n", c->name);
	/* parts it still owed: answer them as unsupported */
	for (struct fwd **p = &g.fwds; *p;) {
		struct fwd *f = *p;
		if (f->fd != c->fd) { p = &f->next; continue; }
		*p = f->next;
		if (f->d && !f->d->split) {
			down_answer(f->d, NULL, mk_error(E_TIMEOUT, "user ack timeout"));
			down_finish(f->d);
		} else if (f->d && --f->d->outstanding == 0) {
			down_finish(f->d);
		}
		cJSON_Delete(f->items);
		free(f);
	}
	for (struct up *u = g.ups; u; u = u->next)
		if (u->fd == c->fd) u->fd = -1;
	for (struct down *d = g.downs; d; d = d->next)	/* its own local requests: nobody to answer */
		if (d->local && d->lfd == c->fd) d->lfd = -1;
	for (int i = 0; i < c->nmethods; i++) free(c->methods[i]);
	for (int i = 0; i < c->ndids; i++) free(c->dids[i]);
	for (int i = 0; i < c->nactions; i++) free(c->actions[i]);
	for (int i = 0; i < c->nevents; i++) free(c->events[i]);
	close(c->fd);
	memset(c, 0, sizeof *c);
	c->fd = -1;
}

static void client_accept(void)
{
	int fd = accept4(g.lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0) return;
	struct ucred cr;
	socklen_t l = sizeof cr;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) ||
	    (cr.uid && (int)cr.uid != config_int(g.cfg, "miot.allow_uid", AGENT_UID))) {
		fprintf(stderr, "miot: refused a client (uid %d)\n", l == sizeof cr ? (int)cr.uid : -1);
		close(fd);
		return;
	}
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd < 0) {
			g.cl[i].fd = fd;
			snprintf(g.cl[i].name, sizeof g.cl[i].name, "pid %d", (int)cr.pid);
			return;
		}
	close(fd);
}

static int listen_local(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof a.sun_path) return -1;
	strcpy(a.sun_path, path);
	char dir[sizeof a.sun_path];
	snprintf(dir, sizeof dir, "%s", path);
	char *slash = strrchr(dir, '/');
	if (slash && slash != dir) { *slash = 0; mkdir(dir, 0755); }
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return -1;
	unlink(path);
	/* open to connect, client_accept decides */
	if (bind(fd, (struct sockaddr *)&a, sizeof a) || chmod(path, 0666) || listen(fd, 8)) { close(fd); return -1; }
	return fd;
}

static void expire(void)
{
	long long t = now_ms();
	if (g.scan.deadline && t >= g.scan.deadline) scan_end("gateway scan timeout");
	for (struct down *d = g.downs, *n; d; d = n) {
		n = d->next;
		if (t < d->expire) continue;
		if (!d->split) down_answer(d, NULL, mk_error(E_TIMEOUT, "user ack timeout"));
		down_finish(d);	/* split: answer with what is there */
	}
	for (struct fwd **p = &g.fwds; *p;) {
		struct fwd *f = *p;
		if (f->d) { p = &f->next; continue; }
		*p = f->next;
		cJSON_Delete(f->items);
		free(f);
	}
	for (struct up **p = &g.ups; *p;) {
		struct up *u = *p;
		if (t < u->expire) { p = &u->next; continue; }
		*p = u->next;
		if (u->internal) {
			cJSON *e = cJSON_Parse("{\"error\":{\"code\":-9999,\"message\":\"timeout\"}}");
			u->internal(e);
			cJSON_Delete(e);
		} else if (u->fd >= 0 && u->client_id) {
			send_error(u->fd, u->client_id, E_TIMEOUT, "timeout");
		}
		up_free(u);
	}
}

static void on_signal(int s) { (void)s; quit = 1; }

static void usage(void)
{
	fprintf(stderr, "usage: lx06-miot [-c config] [-L]\n"
			"       lx06-miot [-c config] -C JSON   send one request on the local bus, print the reply\n"
			"       lx06-miot [-c config] -M UID    register a new mina identity bound to the user UID\n"
			"       lx06-miot [-c config] -B        show the broker the broker list gives the current identity\n"
			"  -c  configuration (key = value), default /etc/lx06/miot.conf\n"
			"  -L  log to syslog\n");
}

/* -B: the broker the list assigns to the current mina identity (the stock selection), vs the stored one */
static int show_broker(const struct config *cfg)
{
	struct config *id = config_load(config_get(cfg, "mina.identity", "/data/lx06/mina.id"));
	const char *devid = config_get(id, "device_id", "");
	char *list = NULL, host[128];
	int port = 0, rc = 1;
	int st = https_request("GET", config_get(cfg, "mina.broker_list_url", "https://broker.mina.mi.com/miwifi-broker/list"),
			       NULL, "MICO/LX06/release/1.94.13", NULL, &list, 15000);
	if (!*devid) fprintf(stderr, "lx06-miot: no mina identity\n");
	else if (st != 200 || !list || minareg_pick_broker(list, devid, host, sizeof host, &port))
		fprintf(stderr, "lx06-miot: no broker list (HTTP %d)\n", st);
	else {
		int same = !strcmp(host, config_get(id, "broker_host", "")) && port == config_int(id, "broker_port", 0);
		printf("%s:%d (%s the stored broker)\n", host, port, same ? "same as" : "differs from");
		rc = 0;
	}
	free(list);
	config_free(id);
	return rc;
}

/* -C: one request through the running daemon ({"method":..,"params":..}; an id is added) */
static int call(const struct config *cfg, const char *json)
{
	cJSON *m = cJSON_Parse(json);
	if (!cJSON_IsObject(m)) { fprintf(stderr, "lx06-miot: not a JSON object\n"); cJSON_Delete(m); return 2; }
	if (!cJSON_GetObjectItem(m, "id")) cJSON_AddNumberToObject(m, "id", 1);
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	int binding = method && !strcmp(method, "_local.miot_bind_device");
	int scanning = binding || (method && !strcmp(method, "_local.miot_device_scan"));
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", config_get(cfg, "miot.socket", "/run/lx06/miot.sock"));
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	char *s = cJSON_PrintUnformatted(m);
	cJSON_Delete(m);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) || !s || send(fd, s, strlen(s), 0) < 0) {
		fprintf(stderr, "lx06-miot: cannot reach %s (%s)\n", a.sun_path, strerror(errno));
		free(s);
		if (fd >= 0) close(fd);
		return 1;
	}
	free(s);
	char *buf = malloc(MAX_MSG + 1);
	struct timeval tv = { .tv_sec = binding ? 1310 : 35 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	int rc = 1;
	for (;;) {	/* skip status broadcasts */
		ssize_t r = buf ? recv(fd, buf, MAX_MSG, 0) : -1;
		if (r <= 0) { fprintf(stderr, "lx06-miot: no reply\n"); break; }
		buf[r] = 0;
		cJSON *j = cJSON_Parse(buf);
		int reply = j && cJSON_GetObjectItem(j, "id") && !cJSON_GetObjectItem(j, "method");
		if (scanning) {
			const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(j, "method"));
			reply = (reply && cJSON_GetObjectItem(j, "error")) ||
				(event && !strcmp(event, binding ? "_local.miot_bind_device_result" : "_local.miot_device_scan_result"));
		}
		cJSON_Delete(j);
		if (!reply) continue;
		puts(buf);
		rc = 0;
		break;
	}
	free(buf);
	close(fd);
	return rc;
}

int main(int argc, char **argv)
{
	const char *conf = "/etc/lx06/miot.conf", *request = NULL, *mina_uid = NULL;
	int opt, use_syslog = 0, broker = 0;
	if (access("/data/lx06/miot.conf", R_OK) == 0) conf = "/data/lx06/miot.conf";
	while ((opt = getopt(argc, argv, "c:LC:M:Bh")) != -1) {
		if (opt == 'c') conf = optarg;
		else if (opt == 'M') mina_uid = optarg;
		else if (opt == 'B') broker = 1;
		else if (opt == 'L') use_syslog = 1;
		else if (opt == 'C') request = optarg;
		else { usage(); return opt == 'h' ? 0 : 2; }
	}
	if (use_syslog) {	/* stderr -> logger (busybox) */
		FILE *lg = popen("exec logger -t lx06-miot", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	struct config *cfg = config_load(conf);
	if (request) {
		int rc = call(cfg, request);
		config_free(cfg);
		return rc;
	}
	if (mina_uid) {
		int rc = minareg_now(cfg, mina_uid) ? 1 : 0;
		config_free(cfg);
		return rc;
	}
	if (broker) {
		int rc = show_broker(cfg);
		config_free(cfg);
		return rc;
	}
	g.cfg = cfg;
	g.started = now_ms();
	g.next_local_id = 1;
	srandom((unsigned)time(NULL) ^ (unsigned)getpid());
	g.next_cloud_id = 100000 + random() % 1000000;
	for (int i = 0; i < MAX_CLIENTS; i++) g.cl[i].fd = -1;
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);

	g.dev = device_new(cfg);
	struct cloud_cb cb = { .online = on_online, .offline = on_offline, .message = on_message };
	g.cloud = cloud_new(cfg, &cb);
	struct mina_cb mcb = { .ubus = on_ubus };
	g.mina = mina_new(cfg, &mcb);
	if (!g.mina) fprintf(stderr, "miot: no mina identity, app settings channel off\n");
	const char *sock = config_get(cfg, "miot.socket", "/run/lx06/miot.sock");
	g.lfd = listen_local(sock);
	if (!g.dev || !g.cloud || g.lfd < 0) {
		fprintf(stderr, "miot: cannot start (%s)\n", !g.cloud ? "identity" : g.lfd < 0 ? sock : "device");
		return 1;
	}
	fprintf(stderr, "miot: started (%s)\n", sock);
	settings_changed();	/* publish initial night state and write the LED hook state file */
	g.keys_fd = -1;
	g.keys_retry_ms = g.started;
	keys_tick();

	while (!quit) {
		struct pollfd p[7 + MAX_CLIENTS];
		int n = 0, ci[MAX_CLIENTS], nc = 0;
		p[n++] = (struct pollfd){ .fd = g.lfd, .events = POLLIN };
		int cloud_at = n, has_cloud = cloud_pollfd(g.cloud, &p[n]);
		n += has_cloud;
		int mina_at = n, has_mina = mina_pollfd(g.mina, &p[n]);
		n += has_mina;
		int keys_at = n, has_keys = g.keys_fd >= 0;
		if (has_keys) p[n++] = (struct pollfd){ .fd = g.keys_fd, .events = POLLIN };
		int places_at = n, has_places = g.places.pid > 0;
		if (has_places) p[n++] = (struct pollfd){ .fd = g.places.fd, .events = POLLIN };
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (g.cl[i].fd >= 0) { ci[nc++] = i; p[n++] = (struct pollfd){ .fd = g.cl[i].fd, .events = POLLIN }; }
		int to = cloud_timeout_ms(g.cloud);
		if (g.mina && mina_timeout_ms(g.mina) < to) to = mina_timeout_ms(g.mina);
		if ((g.downs || g.ups) && to > 1000) to = 1000;
		if (g.play_down_ms && !g.play_held) {
			long long d = g.play_down_ms + PLAY_HOLD_MS - now_ms();
			if (d < 0) d = 0;
			if (d < to) to = (int)d;
		}
		if (g.vol_dir) {
			long long d = g.vol_next_ms - now_ms();
			if (d < 0) d = 0;
			if (d < to) to = (int)d;
		}
		if (to > 1000) to = 1000;
		if (poll(p, (nfds_t)n, to) < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (p[0].revents & POLLIN) client_accept();
		if (has_cloud) cloud_handle(g.cloud, &p[cloud_at]);
		if (has_mina) mina_handle(g.mina, &p[mina_at]);
		if (has_keys && (p[keys_at].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) keys_poll_events();
		if (has_places && p[places_at].revents) places_read();
		for (int k = 0; k < nc; k++) {
			struct pollfd *q = &p[n - nc + k];
			struct client *c = &g.cl[ci[k]];
			if (c->fd != q->fd || !q->revents) continue;
			char *buf = malloc(MAX_MSG + 1);
			ssize_t r = buf ? recv(c->fd, buf, MAX_MSG, MSG_DONTWAIT) : -1;
			if (r <= 0) {
				if (r == 0 || (errno != EAGAIN && errno != EINTR)) client_close(c);
			} else {
				buf[r] = 0;
				cJSON *m = cJSON_Parse(buf);
				if (m) client_msg(c, m);
				else fprintf(stderr, "miot: %s sent an unparsable message\n", c->name);
				cJSON_Delete(m);
			}
			free(buf);
		}
		cloud_tick(g.cloud);
		mina_tick(g.mina);
		renew_check();
		expire();
		nightmode_check();
		keys_tick();
		minareg_tick();
	}
	if (g.minareg.pid > 0) { kill(g.minareg.pid, SIGTERM); waitpid(g.minareg.pid, NULL, 0); }
	if (g.keys_fd >= 0) close(g.keys_fd);
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (g.cl[i].fd >= 0) client_close(&g.cl[i]);
	close(g.lfd);
	unlink(sock);
	while (g.downs) down_finish(g.downs);	/* mina requests still owed die with the channel */
	mina_free(g.mina);
	cloud_free(g.cloud);
	device_free(g.dev);
	cJSON_Delete(g.subdevices);
	while (g.ups) { struct up *u = g.ups; g.ups = u->next; up_free(u); }
	config_free(cfg);
	return 0;
}
