/* Exercise mina's sealed requests and replies, the app dispatcher and owner changes without a broker. */
#define _GNU_SOURCE
#define now_ms mina_now_ms
#include "../src/mina.c"
#undef now_ms
#define main miot_main
#include "../src/miot.c"
#undef main
#include <assert.h>

static const char *response = "{\"code\":0,\"data\":4294967299}";
static const char *places;	/* NULL: hangs */
static int peer;

int https_request(const char *method, const char *url, const char *body, const char *agent,
		  const char *cookie, char **resp, int timeout)
{
	assert(agent && timeout > 0);
	if (strstr(url, "/device_token/v2/renew")) {
		assert(!strcmp(method, "POST") && !strncmp(body, "hash_algorithm=SHA256&requestId=", 32));
		assert(strstr(cookie, "deviceId=first;") && strstr(cookie, "userId=4294967299"));
		*resp = strdup("{\"code\":0,\"data\":{\"token\":\"T+/2=\",\"signature\":\"S2\"}}");
		return 200;
	}
	assert(!strcmp(method, "GET") && !body);
	if (strstr(url, "/getDeviceInfoByDid?")) {
		assert(strstr(url, "uid=4294967299&deviceId=first&dids=1,blt.3.a"));
		assert(strstr(cookie, "deviceTokenV2=T+/2=; signatureV2=S2"));
		if (!places) pause();
		*resp = strdup(places);
		return 200;
	}
	assert(strstr(url, "/device/super_admin?master=true&requestId=") && strstr(url, "&userId="));
	assert(strstr(cookie, "deviceId=first;") && strstr(cookie, "deviceToken=") && strstr(cookie, "sn=demo1234"));
	if (!response) pause(); /* unbind while HTTPS is blocked */
	*resp = strdup(response);
	return 200;
}

static void identity(const char *id)
{
	FILE *f = fopen("speaker.id", "w");
	assert(f);
	fprintf(f, "device_id = %s\nbroker_host = example.invalid\nsn = demo1234\n"
		"channel_secret = AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\n", id);
	assert(!fclose(f));
}

static void connect_app(void)
{
	struct mina_cb cb = { .ubus = on_ubus };
	g.mina = mina_new(g.cfg, &cb);
	assert(g.mina && !g.mina->revoked);
	int pair[2];
	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
	g.mina->fd = pair[0];
	peer = pair[1];
	g.mina->state = S_ONLINE;
}

static cJSON *request(const char *uri, const char *query, int code)
{
	struct buf b = { 0 }, packet = { 0 };
	assert(!put8(&b, 5) && !put8(&b, 1));
	const char *fields[] = { "info", "reply", uri, "POST", query };
	for (unsigned i = 0; i < 5; i++) assert(!put_str(&b, fields[i], strlen(fields[i])));
	assert(!seal(g.mina, b.p, b.len, &packet));
	on_publish(g.mina, g.mina->devid, packet.p, packet.len);
	free(b.p);
	free(packet.p);
	unsigned char buf[4096];
	ssize_t n = recv(peer, buf, sizeof buf, MSG_DONTWAIT);
	assert(n > 10 && buf[0] == 0x30);
	size_t k = 1, len = 0, shift = 0;
	do {
		assert(k < (size_t)n && shift <= 21);
		len |= (size_t)(buf[k] & 127) << shift;
		shift += 7;
	} while (buf[k++] & 128);
	assert(k + len == (size_t)n && !memcmp(buf + k, "\0\5reply", 7));
	unsigned char *plain = unseal(g.mina, buf + k + 7, len - 7, &len);
	assert(plain && len > 4 && plain[0] == 6 && plain[1] == 1);
	const unsigned char *p = plain + 4, *end = plain + len, *s;
	assert(!get_str(&p, end, &s, &len) && len == strlen(uri) && !memcmp(s, uri, len));
	assert(!get_str(&p, end, &s, &len) && len == 4 && !memcmp(s, "info", 4));
	assert(end - p >= 2 && !p[0] && !p[1]);
	p += 2;
	assert(!get_str(&p, end, &s, &len) && p == end);
	cJSON *reply = cJSON_ParseWithLength((const char *)s, len);
	free(plain);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(reply, "code")) == code);
	cJSON *data = cJSON_DetachItemFromObject(reply, "data");
	cJSON_Delete(reply);
	return data;
}

static void sync_now(void)
{
	assert(!request("/internal/sync_admin_status", "", 0));
	struct pollfd p = { .fd = g.mina->admin_fd, .events = POLLIN };
	assert(poll(&p, 1, 2000) == 1);
	for (int i = 0; i < 100 && g.mina->admin_pid; i++) {
		admin_finish(g.mina, 0);
		if (g.mina->admin_pid) usleep(1000);
	}
	assert(!g.mina->admin_pid);
}

static void turn_places(void)
{
	while (g.places.pid) {
		struct pollfd p = { .fd = g.places.fd, .events = POLLIN };
		assert(poll(&p, 1, 5000) == 1);
		places_read();
	}
}

static void ask_places(int fd, const char *params, const char *want)
{
	char m[256], buf[1024];
	snprintf(m, sizeof m, "{\"id\":7,\"method\":\"local.places\",\"params\":%s}", params);
	cJSON *j = cJSON_Parse(m);
	client_msg(&g.cl[0], j);
	cJSON_Delete(j);
	if (!want) return;
	turn_places();
	ssize_t n = recv(fd, buf, sizeof buf - 1, MSG_DONTWAIT);
	assert(n > 0);
	buf[n] = 0;
	if (!strstr(buf, want)) { fprintf(stderr, "%s\n", buf); abort(); }
}

/* names and rooms by the speaker's own identity */
static void test_places(void)
{
	int pair[2];
	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
	g.cl[0].fd = pair[0];
	places = "{\"status\":1,\"data\":[{\"did\":\"1\",\"deviceName\":\"Mi AI Speaker Pro   \",\"roomName\":\"书房\",\"uid\":5},"
		 "{\"did\":\"blt.3.a\",\"deviceName\":\"灯\"}]}";
	const char *two = "{\"dids\":[\"1\",\"blt.3.a\"]}";
	ask_places(pair[1], two, "{\"id\":7,\"result\":[{\"did\":\"1\",\"name\":\"Mi AI Speaker Pro\",\"room\":\"书房\"},"
			"{\"did\":\"blt.3.a\",\"name\":\"灯\",\"room\":\"\"}]}");
	long long owner = g.mina->owner;
	g.mina->owner = 0;	/* asked first */
	ask_places(pair[1], two, "\"room\":\"书房\"");
	g.mina->owner = owner;
	ask_places(pair[1], "{\"dids\":[\"1&uid=2\"]}", "bad dids");
	ask_places(pair[1], "{\"dids\":[]}", "bad dids");
	places = "{\"status\":-1,\"data\":\"validateDeviceToken failed\"}";
	ask_places(pair[1], two, "no answer");
	places = NULL;
	ask_places(pair[1], two, NULL);
	assert(g.places.pid);
	places_request(pair[0], NULL, cJSON_GetObjectItem(g.places.id, "none"));	/* no dids: refused, not lost */
	client_close(&g.cl[0]);	/* the child does not outlive its requester */
	assert(!g.places.pid && g.cl[0].fd < 0);
	close(pair[1]);
	g.mina->revoked = 1;
	int fd;
	assert(mina_places_start(g.mina, "1", &fd) < 0);
	g.mina->revoked = 0;
}

int main(void)
{
	char dir[] = "/tmp/lx06-mina-XXXXXX";
	assert(mkdtemp(dir) && !chdir(dir));
	identity("first");
	FILE *f = fopen("config", "w");
	assert(f);
	fputs("mina.identity = speaker.id\naivs.identity = speaker.id\nmiot.state_file = state\n", f);
	fclose(f);
	struct config *cfg = config_load("config");
	g.cfg = cfg;
	g.dev = device_new(cfg);
	for (int i = 0; i < MAX_CLIENTS; i++) g.cl[i].fd = -1;
	connect_app();
	cJSON *data = request("/internal/ubus", "path=mibt&method=status&message=%7B%22btmode%22%3A%22classic%22%7D", 0);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(data, "code")) == 0);
	cJSON *bt = cJSON_Parse(cJSON_GetStringValue(cJSON_GetObjectItem(data, "info")));
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(bt, "role")) == 2);
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bt, "enable")), "false"));
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bt, "mesh_is_support")), "true"));
	assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bt, "btname")), "小爱音箱-1234"));
	assert(cJSON_IsArray(cJSON_GetObjectItem(bt, "devices_list")));
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(bt, "connect")) == 0);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(bt, "discover")) == 0);
	cJSON_Delete(bt);
	cJSON_Delete(data);
	assert(!request("/internal/ubus", "path=mibt&method=status&message={\"btmode\":\"ble\"}", 900));
	data = request("/internal/ubus", "path=mediaplayer&method=get_dlna_status&message={}", 0);
	assert(cJSON_GetNumberValue(cJSON_GetObjectItem(data, "info")) == 0);
	cJSON_Delete(data);
	sync_now();
	assert(g.mina->owner == 4294967299LL);
	struct stat st;
	assert(!stat("speaker.id.admin", &st) && (st.st_mode & 0777) == 0600);
	test_places();
	response = "{\"code\":0,\"data\":null}";
	sync_now();
	assert(g.mina->owner == 4294967299LL);
	mina_free(g.mina);
	close(peer);
	connect_app();
	assert(g.mina->owner == 4294967299LL);
	response = "{\"code\":612}";
	sync_now();
	assert(!g.mina->owner && !g.mina->revoked);
	response = NULL;
	assert(!request("/internal/sync_admin_status", "", 0));
	assert(!request("/internal/ping", "", 0));
	/* The old channel receives unbind between registration and the channel reload. */
	identity("second");
	assert(!request("/internal/unbind_device", "", 0));
	assert(g.mina->revoked && !g.mina->admin_pid && g.mina->fd < 0);
	mina_free(g.mina);
	close(peer);
	connect_app();
	assert(!strcmp(g.mina->devid, "second") && !g.mina->owner);
	assert(!request("/internal/unbind_device", "", 0));
	mina_free(g.mina);
	close(peer);
	struct mina_cb cb = { .ubus = on_ubus };
	g.mina = mina_new(cfg, &cb);
	assert(g.mina && g.mina->revoked && mina_timeout_ms(g.mina) > 0);
	mina_free(g.mina);
	device_free(g.dev);
	config_free(cfg);
	unlink("config"); unlink("speaker.id"); unlink("speaker.id.admin"); unlink("state");
	assert(!chdir("/") && !rmdir(dir));
	puts("mina: classic speaker, DLNA, owner sync, names and rooms, late and current unbind passed");
}
