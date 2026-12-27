#define _GNU_SOURCE
#define main miot_main
#include "../src/miot.c"
#undef main

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)

static int peers[3];

static void message(int client, const char *text)
{
	cJSON *m = cJSON_Parse(text);
	CHECK(m);
	client_msg(&g.cl[client], m);
	cJSON_Delete(m);
}

static cJSON *receive(int client)
{
	char text[2048];
	ssize_t n = recv(peers[client], text, sizeof text - 1, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return NULL;
	CHECK(n > 0);
	text[n] = 0;
	cJSON *m = cJSON_Parse(text);
	CHECK(m);
	return m;
}

static int error_code(int client)
{
	cJSON *m = receive(client);
	CHECK(cJSON_IsObject(cJSON_GetObjectItem(m, "error")));
	int code = cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(m, "error"), "code"));
	cJSON_Delete(m);
	return code;
}

static void reply(int client, long long id, const char *tail)
{
	char text[1024];
	snprintf(text, sizeof text, "{\"id\":%lld,%s}", id, tail);
	message(client, text);
}

static void start(void)
{
	message(1, "{\"id\":\"caller-id\",\"method\":\"_local.miot_device_scan\",\"params\":{\"scan_timeout\":2}}");
	cJSON *r = receive(0);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(r, "id")) == g.scan.id);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "scan_timeout")) == 2);
	cJSON_Delete(r);
}

int main(void)
{
	for (int i = 0; i < MAX_CLIENTS; i++) g.cl[i].fd = -1;
	for (int i = 0; i < 3; i++) {
		int fds[2];
		CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
		g.cl[i].fd = fds[0];
		peers[i] = fds[1];
	}
	g.next_local_id = 77;
	message(1, "{\"id\":1,\"method\":\"_local.miot_device_scan\",\"params\":{}}");
	CHECK(error_code(1) == -32601 && !g.scan.deadline);
	message(0, "{\"id\":1,\"method\":\"local.register\",\"params\":{\"name\":\"test-gateway\",\"methods\":[\"_local.miot_device_scan\",\"_local.mesh_capabilities\",\"_local.miot_bind_device\"]}}");
	cJSON_Delete(receive(0));
	start();
	long long first = g.scan.id;
	message(2, "{\"id\":2,\"method\":\"_local.miot_device_scan\",\"params\":{}}");
	CHECK(error_code(2) == -32001);
	reply(2, first, "\"method\":\"_local.miot_device_scan_result\",\"params\":[]");
	CHECK(!receive(1) && g.scan.deadline);
	reply(0, first, "\"result\":\"ok\"");
	cJSON *m = receive(1);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "id")), "caller-id") && g.scan.deadline);
	cJSON_Delete(m);
	reply(0, first, "\"method\":\"_local.miot_device_scan_result\",\"params\":[]");
	m = receive(1);
	CHECK(cJSON_IsArray(cJSON_GetObjectItem(m, "params")) && !g.scan.deadline);
	cJSON_Delete(m);
	reply(0, first, "\"method\":\"_local.miot_device_scan_result\",\"params\":[]");
	CHECK(!receive(1) && !receive(2));
	start();
	CHECK(g.scan.id != first);
	reply(0, first, "\"result\":\"ok\"");
	CHECK(!receive(1));
	reply(0, g.scan.id, "\"error\":{\"code\":-32602,\"message\":\"invalid\"}");
	CHECK(error_code(1) == -32602 && !g.scan.deadline);
	start();
	g.scan.deadline = now_ms();
	expire();
	CHECK(error_code(1) == E_TIMEOUT && !g.scan.deadline);
	start();
	client_close(&g.cl[1]);
	CHECK(!g.scan.deadline);
	message(2, "{\"id\":2,\"method\":\"_local.mesh_capabilities\",\"params\":{\"uuid\":\"test\"}}");
	cJSON_Delete(receive(0));
	CHECK(!g.scan.async);
	reply(0, g.scan.id, "\"result\":{\"elements\":1}");
	m = receive(2);
	CHECK(cJSON_GetObjectItem(m, "result") && !g.scan.deadline);
	cJSON_Delete(m);
	/* bind: ACK, then only its own result ends it; a long deadline */
	message(2, "{\"id\":\"bind-1\",\"method\":\"_local.miot_bind_device\",\"params\":{\"uuid\":\"u\"}}");
	m = receive(0);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "method")), "_local.miot_bind_device"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(m, "id")) == g.scan.id && g.scan.async);
	CHECK(g.scan.deadline > now_ms() + 600000);
	cJSON_Delete(m);
	reply(0, g.scan.id, "\"result\":\"ok\"");
	m = receive(2);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "id")), "bind-1") && g.scan.deadline);
	cJSON_Delete(m);
	reply(0, g.scan.id, "\"method\":\"_local.miot_device_scan_result\",\"params\":[]");
	CHECK(!receive(2) && g.scan.deadline);
	reply(0, g.scan.id, "\"method\":\"_local.miot_bind_device_result\",\"params\":{\"succeeded\":[],\"failed\":[]}");
	m = receive(2);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "method")), "_local.miot_bind_device_result"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "id")), "bind-1") && !g.scan.deadline);
	cJSON_Delete(m);
	message(2, "{\"id\":3,\"method\":\"_local.miot_device_scan\",\"params\":{}}");
	cJSON_Delete(receive(0));
	client_close(&g.cl[0]);
	CHECK(error_code(2) == E_TIMEOUT && !g.scan.deadline);
	message(2, "{\"id\":4,\"method\":\"_local.miot_bind_device\",\"params\":{}}");
	CHECK(error_code(2) == -32601); /* must not escape to cloud */
	client_close(&g.cl[2]);
	for (int i = 0; i < 3; i++) close(peers[i]);
	puts("local scan routing: ACK, origin, busy, stale reply, expiry, bind and disconnect passed");
	return 0;
}
