/* Local control on the miot bus: get/set_properties, action and claimed methods from a local client are
 * routed like the cloud's requests and answered on the bus; event mirroring; action claims; devices. */
#define _GNU_SOURCE
#define main miot_main
#include "../src/miot.c"
#undef main

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)

enum { AGENT, MESH, ASSIST, IR, NPEER };
static int peers[NPEER];

static void message(int client, const char *text)
{
	cJSON *m = cJSON_Parse(text);
	CHECK(m);
	client_msg(&g.cl[client], m);
	cJSON_Delete(m);
}

static cJSON *receive(int client)
{
	char text[8192];
	ssize_t n = recv(peers[client], text, sizeof text - 1, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return NULL;
	CHECK(n > 0);
	text[n] = 0;
	cJSON *m = cJSON_Parse(text);
	CHECK(m);
	return m;
}

static void drain(int client) { cJSON *m; while ((m = receive(client))) cJSON_Delete(m); }

static const char *str(const cJSON *o, const char *k) { return cJSON_GetStringValue(cJSON_GetObjectItem(o, k)); }
static double num(const cJSON *o, const char *k) { return cJSON_GetNumberValue(cJSON_GetObjectItem(o, k)); }

int main(void)
{
	/* the shipped settings let the agent in */
	struct config *shipped = config_load("package/lx06-miot/miot.conf");
	CHECK(shipped && config_int(shipped, "miot.allow_uid", AGENT_UID) == AGENT_UID);
	config_free(shipped);
	char dir[] = "/tmp/lx06-miot-local-XXXXXX";
	CHECK(mkdtemp(dir));
	char conf[256], text[512];
	snprintf(conf, sizeof conf, "%s/miot.conf", dir);
	snprintf(text, sizeof text, "miot.state_file = %s/state\naivs.identity = %s/none\nmiot.nightmode_file = %s/nm\n",
		 dir, dir, dir);
	FILE *f = fopen(conf, "w");
	CHECK(f);
	fputs(text, f);
	fclose(f);
	struct config *cfg = config_load(conf);
	g.cfg = cfg;
	g.dev = device_new(cfg);
	CHECK(g.dev);
	for (int i = 0; i < MAX_CLIENTS; i++) g.cl[i].fd = -1;
	for (int i = 0; i < NPEER; i++) {
		int fds[2];
		CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
		g.cl[i].fd = fds[0];
		peers[i] = fds[1];
	}
	g.next_local_id = 500;
	message(MESH, "{\"id\":1,\"method\":\"local.register\",\"params\":{\"name\":\"mesh\",\"dids\":[\"*\"]}}");
	message(ASSIST, "{\"id\":1,\"method\":\"local.register\",\"params\":{\"name\":\"assistant\",\"siids\":[3,7]}}");
	message(IR, "{\"id\":1,\"method\":\"local.register\",\"params\":{\"name\":\"ir\",\"methods\":[\"miIO.ir_*\"]}}");
	drain(MESH); drain(ASSIST); drain(IR);
	message(IR, "{\"id\":3,\"method\":\"local.register\",\"params\":{\"dids\":[\"private\",\"*\"]}}");
	cJSON *m = receive(IR);
	CHECK(m && cJSON_GetObjectItem(m, "error") && owner_by_did("private") == g.cl[MESH].fd);
	cJSON_Delete(m);

	/* 1. a mixed property read: the speaker's own volume here, 3.1 to the assistant, a lamp to the gateway */
	message(AGENT, "{\"id\":\"q1\",\"method\":\"get_properties\",\"params\":[{\"siid\":2,\"piid\":1},"
		       "{\"did\":\"\",\"siid\":3,\"piid\":1},{\"did\":\"lamp\",\"siid\":2,\"piid\":1}]}");
	CHECK(!receive(AGENT));				/* waits for both owners */
	cJSON *a = receive(ASSIST);
	m = receive(MESH);
	CHECK(a && m && !strcmp(str(a, "method"), "get_properties") && !strcmp(str(m, "method"), "get_properties"));
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(m, "params")) == 1);
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":[{\"did\":\"lamp\",\"siid\":2,\"piid\":1,\"code\":0,\"value\":true}]}",
		 num(m, "id"));
	message(MESH, text);
	CHECK(!receive(AGENT));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":[{\"did\":\"\",\"siid\":3,\"piid\":1,\"code\":0,\"value\":1}]}",
		 num(a, "id"));
	message(ASSIST, text);
	cJSON_Delete(a);
	cJSON_Delete(m);
	m = receive(AGENT);
	CHECK(m && !strcmp(str(m, "id"), "q1"));
	cJSON *res = cJSON_GetObjectItem(m, "result");
	CHECK(cJSON_GetArraySize(res) == 3);
	CHECK(num(cJSON_GetArrayItem(res, 0), "code") == 0 && cJSON_IsNumber(cJSON_GetObjectItem(cJSON_GetArrayItem(res, 0), "value")));
	CHECK(num(cJSON_GetArrayItem(res, 1), "value") == 1);
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(res, 2), "value")));
	cJSON_Delete(m);
	CHECK(!g.downs);

	/* 2. a write from the bus is applied, answered and reported to the subscribers */
	message(IR, "{\"id\":2,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"properties_changed\"]}}");
	drain(IR);
	message(AGENT, "{\"id\":2,\"method\":\"set_properties\",\"params\":[{\"siid\":2,\"piid\":1,\"value\":30.5}]}");
	m = receive(AGENT);
	CHECK(m && num(cJSON_GetArrayItem(cJSON_GetObjectItem(m, "result"), 0), "code") == -4005);
	cJSON_Delete(m);
	CHECK(!receive(IR));
	message(AGENT, "{\"id\":2,\"method\":\"set_properties\",\"params\":[{\"siid\":2,\"piid\":1,\"value\":37}]}");
	while ((m = receive(AGENT)) && !cJSON_GetObjectItem(m, "result")) cJSON_Delete(m);
	CHECK(m && num(cJSON_GetArrayItem(cJSON_GetObjectItem(m, "result"), 0), "code") == 0);
	cJSON_Delete(m);
	int saw_event = 0, saw_volume = 0;
	while ((m = receive(IR))) {
		const char *meth = str(m, "method");
		if (meth && !strcmp(meth, "local.event")) {
			cJSON *p = cJSON_GetObjectItem(m, "params");
			CHECK(!strcmp(str(p, "method"), "properties_changed") && !strcmp(str(p, "from"), "miot"));
			CHECK(num(cJSON_GetArrayItem(cJSON_GetObjectItem(p, "params"), 0), "value") == 37);
			saw_event++;
		}
		if (meth && !strcmp(meth, "local.volume")) {
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "remote")));
			saw_volume++;
		}
		cJSON_Delete(m);
	}
	CHECK(saw_event == 1 && saw_volume == 1);
	drain(AGENT);
	CHECK(device_volume(g.dev) == 37);
	drain(MESH); drain(ASSIST);

	/* a gateway's report is mirrored (not to its sender), offline too, and still answers offline upstream */
	message(MESH, "{\"id\":9,\"method\":\"properties_changed\",\"params\":[{\"did\":\"lamp\",\"siid\":2,\"piid\":1,\"value\":false}]}");
	m = receive(IR);
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(m, "params"), "from"), "mesh"));
	cJSON_Delete(m);
	CHECK(!receive(AGENT));				/* not subscribed */
	m = receive(MESH);
	CHECK(m && num(cJSON_GetObjectItem(m, "error"), "code") == -30013);
	cJSON_Delete(m);
	/* local-only reports: gateway presence, keys and alarms reach subscribers and never the cloud */
	message(IR, "{\"id\":31,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"local.online\",\"local.key\",\"local.alarm\"]}}");
	drain(IR);
	for (int i = 0; i < 2; i++)		/* the repeated snapshot is not a change */
		message(MESH, "{\"method\":\"local.device_list\",\"params\":{\"devices\":[{\"did\":\"lamp\",\"online\":true}]}}");
	m = receive(IR);
	cJSON *report = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "params");
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(m, "params"), "method"), "local.online"));
	CHECK(!strcmp(str(report, "did"), "lamp") && cJSON_IsTrue(cJSON_GetObjectItem(report, "online")));
	cJSON_Delete(m);
	CHECK(!receive(IR));
	key_handle(&(struct key_event){ .key = LX_KEY_PLAY, .pressed = 1 });
	m = receive(IR);
	report = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "params");
	CHECK(m && !strcmp(str(report, "key"), "play") && cJSON_IsTrue(cJSON_GetObjectItem(report, "pressed")));
	cJSON_Delete(m);
	g.play_down_ms = 0;
	/* only the alarm service (owner of siid 6) may report alarms */
	message(AGENT, "{\"method\":\"local.alarm\",\"params\":{\"id\":\"x\",\"ringing\":true}}");
	CHECK(!receive(IR));
	message(ASSIST, "{\"id\":32,\"method\":\"local.register\",\"params\":{\"name\":\"assistant\",\"siids\":[3,7,6]}}");
	message(ASSIST, "{\"method\":\"local.alarm\",\"params\":{\"id\":\"x\",\"ringing\":true}}");
	m = receive(IR);
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(m, "params"), "method"), "local.alarm"));
	cJSON_Delete(m);
	/* infrared codes, only from the infrared service */
	message(AGENT, "{\"id\":33,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"local.ir\"]}}");
	drain(AGENT);
	message(ASSIST, "{\"method\":\"local.ir\",\"params\":{\"code\":\"x\",\"freq\":38000}}");
	CHECK(!receive(AGENT));
	message(IR, "{\"method\":\"local.ir\",\"params\":{\"code\":\"x\",\"freq\":38000}}");
	m = receive(AGENT);
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "params"), "code"), "x"));
	cJSON_Delete(m);
	/* decoded beacon events of devices whose raw objects went to the cloud: only from the gateway, only reports */
	message(AGENT, "{\"id\":38,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"event_occured\"]}}");
	drain(AGENT);
	const char *unlock = "{\"method\":\"local.report\",\"params\":{\"method\":\"event_occured\",\"params\":"
			     "{\"did\":\"lock\",\"siid\":2,\"eiid\":1020,\"arguments\":[{\"piid\":3,\"value\":2}]}}}";
	message(ASSIST, unlock);
	CHECK(!receive(AGENT));
	message(MESH, "{\"method\":\"local.report\",\"params\":{\"method\":\"local.key\",\"params\":{}}}");
	CHECK(!receive(AGENT));
	message(MESH, unlock);
	m = receive(AGENT);
	report = cJSON_GetObjectItem(m, "params");
	CHECK(m && !strcmp(str(m, "method"), "local.event") && !strcmp(str(report, "method"), "event_occured"));
	CHECK(num(cJSON_GetObjectItem(report, "params"), "eiid") == 1020);
	cJSON_Delete(m);
	CHECK(!receive(MESH));				/* nothing was tried upstream: no offline error */
	/* the phone's player, only from the service that handles it */
	message(AGENT, "{\"id\":35,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"local.bt_media\"]}}");
	drain(AGENT);
	message(MESH, "{\"method\":\"local.bt_media\",\"params\":{\"playing\":true}}");
	CHECK(!receive(AGENT));
	message(ASSIST, "{\"id\":36,\"method\":\"local.register\",\"params\":{\"name\":\"bt\",\"methods\":[\"ubus.mibt.*\"]}}");
	message(ASSIST, "{\"method\":\"local.bt_media\",\"params\":{\"playing\":true}}");
	m = receive(AGENT);
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(m, "params"), "method"), "local.bt_media"));
	cJSON_Delete(m);
	message(ASSIST, "{\"id\":37,\"method\":\"local.register\",\"params\":{\"name\":\"assistant\",\"siids\":[3,7,6]}}");
	message(AGENT, "{\"id\":34,\"method\":\"local.subscribe\",\"params\":{\"events\":[]}}");
	drain(AGENT);
	drain(ASSIST);

	/* _sync.* requests are never mirrored, even with "*" */
	message(IR, "{\"id\":3,\"method\":\"local.subscribe\",\"params\":{\"events\":[\"*\"]}}");
	drain(IR);
	message(MESH, "{\"id\":10,\"method\":\"_sync.ble_mesh_ctl_info\",\"params\":{}}");
	CHECK(!receive(IR));
	drain(MESH);

	/* 3. actions: sub-device to the gateway, the speaker's siid owner, a claimed single action first */
	message(AGENT, "{\"id\":3,\"method\":\"action\",\"params\":{\"did\":\"lamp\",\"siid\":2,\"aiid\":1,\"in\":[]}}");
	m = receive(MESH);
	CHECK(m && !strcmp(str(m, "method"), "action"));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":{\"code\":0,\"out\":[]}}", num(m, "id"));
	cJSON_Delete(m);
	message(MESH, text);
	m = receive(AGENT);
	CHECK(m && num(m, "id") == 3 && num(cJSON_GetObjectItem(m, "result"), "code") == 0);
	cJSON_Delete(m);
	message(AGENT, "{\"id\":4,\"method\":\"local.register\",\"params\":{\"name\":\"agent\",\"actions\":[\"7.4\"]}}");
	drain(AGENT);
	message(IR, "{\"id\":4,\"method\":\"action\",\"params\":{\"siid\":7,\"aiid\":4,\"in\":[{\"piid\":1,\"value\":\"开灯\"}]}}");
	m = receive(AGENT);
	CHECK(m && !strcmp(str(m, "method"), "action"));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":{\"code\":0,\"out\":[]}}", num(m, "id"));
	cJSON_Delete(m);
	CHECK(!receive(ASSIST));
	message(AGENT, text);
	while ((m = receive(IR)) && !cJSON_GetObjectItem(m, "result")) cJSON_Delete(m);
	CHECK(m && num(m, "id") == 4 && num(cJSON_GetObjectItem(m, "result"), "code") == 0);
	cJSON_Delete(m);
	message(IR, "{\"id\":5,\"method\":\"action\",\"params\":{\"siid\":7,\"aiid\":1,\"in\":[]}}");
	m = receive(ASSIST);
	CHECK(m && !strcmp(str(m, "method"), "action"));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":{\"code\":0,\"out\":[]}}", num(m, "id"));
	cJSON_Delete(m);
	message(ASSIST, text);
	while ((m = receive(IR)) && !cJSON_GetObjectItem(m, "result")) cJSON_Delete(m);
	CHECK(m && num(m, "id") == 5 && num(cJSON_GetObjectItem(m, "result"), "code") == 0);
	cJSON_Delete(m);
	/* nobody owns siid 8 */
	message(IR, "{\"id\":6,\"method\":\"action\",\"params\":{\"siid\":8,\"aiid\":1,\"in\":[]}}");
	while ((m = receive(IR)) && !cJSON_GetObjectItem(m, "result")) cJSON_Delete(m);
	CHECK(m && num(m, "id") == 6 && num(cJSON_GetObjectItem(m, "result"), "code") == E_UNSUPPORTED);
	cJSON_Delete(m);

	/* 4. a claimed method (IR) from a local client goes to its owner, not the cloud */
	message(AGENT, "{\"id\":7,\"method\":\"miIO.ir_play\",\"params\":{\"code\":\"x\",\"freq\":38000}}");
	m = receive(IR);
	CHECK(m && !strcmp(str(m, "method"), "miIO.ir_play"));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":[\"ok\"]}", num(m, "id"));
	cJSON_Delete(m);
	message(IR, text);
	m = receive(AGENT);
	CHECK(m && num(m, "id") == 7 && cJSON_IsArray(cJSON_GetObjectItem(m, "result")));
	cJSON_Delete(m);

	/* 5. the requester leaves before the owner answers: the late answer goes nowhere, nothing leaks */
	message(AGENT, "{\"id\":8,\"method\":\"get_properties\",\"params\":[{\"did\":\"lamp\",\"siid\":2,\"piid\":1}]}");
	m = receive(MESH);
	CHECK(m);
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":[{\"did\":\"lamp\",\"siid\":2,\"piid\":1,\"code\":0,\"value\":true}]}",
		 num(m, "id"));
	cJSON_Delete(m);
	client_close(&g.cl[AGENT]);
	close(peers[AGENT]);
	message(MESH, text);
	CHECK(!g.downs);
	/* an owner that never answers: the local caller gets the timeout per item */
	message(IR, "{\"id\":9,\"method\":\"get_properties\",\"params\":[{\"did\":\"lamp\",\"siid\":2,\"piid\":1}]}");
	drain(MESH);
	for (struct down *d = g.downs; d; d = d->next) d->expire = 0;
	expire();
	while ((m = receive(IR)) && !cJSON_GetObjectItem(m, "result")) cJSON_Delete(m);
	CHECK(m && num(cJSON_GetArrayItem(cJSON_GetObjectItem(m, "result"), 0), "code") == E_UNSUPPORTED);
	cJSON_Delete(m);
	expire();

	/* 6. local.devices: self + the gateway snapshot */
	message(MESH, "{\"method\":\"local.device_list\",\"params\":{\"devices\":[{\"did\":\"lamp\",\"type\":\"mesh\",\"online\":true}]}}");
	message(IR, "{\"id\":10,\"method\":\"local.devices\"}");
	m = receive(IR);
	CHECK(m && cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "devices")) == 1);
	CHECK(!strcmp(str(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "result"), "self"), "cloud"), "offline"));
	cJSON_Delete(m);
	/* notifications without an id are not local control requests and get no answer */
	message(IR, "{\"method\":\"get_properties\",\"params\":[]}");
	CHECK(!receive(IR) && !g.downs);

	/* A live A2DP service wins over the disabled status. Losing it restores local replies. */
	message(ASSIST, "{\"id\":11,\"method\":\"local.register\",\"params\":{\"name\":\"bt\",\"methods\":[\"ubus.mibt.*\"]}}");
	drain(ASSIST);
	const char *status = "{\"id\":12,\"method\":\"ubus.mibt.status\",\"params\":{\"btmode\":\"classic\"}}";
	message(IR, status);
	m = receive(ASSIST);
	CHECK(m && !strcmp(str(m, "method"), "ubus.mibt.status"));
	snprintf(text, sizeof text, "{\"id\":%.0f,\"result\":{\"code\":0,\"info\":\"live\"}}", num(m, "id"));
	cJSON_Delete(m);
	message(ASSIST, text);
	m = receive(IR);
	CHECK(m && !strcmp(str(cJSON_GetObjectItem(m, "result"), "info"), "live"));
	cJSON_Delete(m);
	client_close(&g.cl[ASSIST]);
	close(peers[ASSIST]);
	message(IR, status);
	m = receive(IR);
	cJSON *bt = cJSON_Parse(str(cJSON_GetObjectItem(m, "result"), "info"));
	CHECK(bt && !strcmp(str(bt, "enable"), "false"));
	cJSON_Delete(bt);
	cJSON_Delete(m);

	for (int i = 0; i < NPEER; i++)
		if (g.cl[i].fd >= 0) { client_close(&g.cl[i]); close(peers[i]); }
	device_free(g.dev);
	cJSON_Delete(g.subdevices);
	config_free(cfg);
	char cmd[300];
	snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
	if (system(cmd)) {}
	puts("local control: routing, split replies, events, action claims, methods, disconnect, timeout, devices passed");
	return 0;
}
