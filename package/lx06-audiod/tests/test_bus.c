#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define main audiod_main
#include "../src/audiod.c"
#undef main

static int sv[2];

static void reset_state(struct server *s)
{
	memset(s, 0, sizeof *s);
	for (int i = 0; i < MAX_CLIENTS; i++) s->ev[i].fd = s->asr_wait[i] = s->asr_live[i] = -1;
	memset(MB.did, 0, sizeof MB.did);
	MB.fd = sv[0];
	mic_muted = mic_changed = 0;
}

static cJSON *read_msg(void)
{
	char buf[8192];
	ssize_t n = recv(sv[1], buf, sizeof buf - 1, 0);
	if (n <= 0) return NULL;
	buf[n] = 0;
	return cJSON_Parse(buf);
}

static int expect_no_msg(void)
{
	char buf[16];
	ssize_t n = recv(sv[1], buf, sizeof buf, MSG_DONTWAIT);
	return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

static int send_req(const char *json, struct server *s, struct afe *afe, int *utt)
{
	cJSON *m = cJSON_Parse(json);
	if (!m) { printf("FAIL bad test json\n"); return -1; }
	bus_request(m, s, afe, utt);
	cJSON_Delete(m);
	return 0;
}

static int test_bus(void)
{
	struct server srv;
	struct afe_config cfg;
	afe_default_config(&cfg);
	cfg.aec = 0;
	struct afe *afe = afe_new(&cfg);
	if (!afe) return 1;
	int utt = 0;
	reset_state(&srv);

	/* startup cached property query sets the owner state */
	if (send_req("{\"id\":-3,\"result\":{\"value\":true}}", &srv, afe, &utt)) return 1;
	if (!mic_muted || !mic_changed) { printf("FAIL initial mic state\n"); return 1; }
	if (!expect_no_msg()) { printf("FAIL unexpected reply for cached state\n"); return 1; }
	mic_muted = mic_changed = 0;

	/* get_properties: 4.1 answered, others unsupported */
	if (send_req("{\"id\":7,\"method\":\"get_properties\",\"params\":["
		     "{\"did\":\"spk\",\"siid\":4,\"piid\":1},{\"did\":\"spk\",\"siid\":2,\"piid\":1}]}",
		     &srv, afe, &utt)) return 1;
	cJSON *r = read_msg();
	if (!r) { printf("FAIL get_properties reply\n"); return 1; }
	cJSON *res = cJSON_GetObjectItem(r, "result");
	if (!cJSON_IsArray(res) || cJSON_GetArraySize(res) != 2) { printf("FAIL get result shape\n"); return 1; }
	cJSON *a = cJSON_GetArrayItem(res, 0), *b = cJSON_GetArrayItem(res, 1);
	if (cJSON_GetNumberValue(cJSON_GetObjectItem(a, "code")) != 0 ||
	    !cJSON_IsFalse(cJSON_GetObjectItem(a, "value")) ||
	    cJSON_GetNumberValue(cJSON_GetObjectItem(b, "code")) != -4003) {
		printf("FAIL get_properties contents\n");
		return 1;
	}
	cJSON_Delete(r);

	/* set_properties true: notification then reply, ASR closed, utterance cancelled */
	int ap[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, ap)) return 1;
	srv.asr_live[0] = ap[0];
	utt = 1;
	int saved = dup(1), nul = open("/dev/null", O_WRONLY);
	if (nul >= 0) dup2(nul, 1);
	if (send_req("{\"id\":8,\"method\":\"set_properties\",\"params\":["
		     "{\"did\":\"spk\",\"siid\":4,\"piid\":1,\"value\":true}]}", &srv, afe, &utt)) return 1;
	fflush(stdout);
	if (saved >= 0) { dup2(saved, 1); close(saved); }
	if (nul >= 0) close(nul);
	r = read_msg();
	if (!r || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "local.micmute") ||
	    !cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "mute"))) {
		printf("FAIL mute notification\n");
		return 1;
	}
	cJSON_Delete(r);
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(r, "result"), 0), "code")) != 0) {
		printf("FAIL set_properties reply\n");
		return 1;
	}
	cJSON_Delete(r);
	if (!mic_muted || !mic_changed || utt != 0 || srv.asr_live[0] != -1) {
		printf("FAIL mute state/stream\n");
		return 1;
	}
	char c = 0;
	if (read(ap[1], &c, 1) != 0) { printf("FAIL asr socket not closed\n"); return 1; }
	close(ap[1]);
	mic_changed = 0;

	/* get_properties now reports true */
	if (send_req("{\"id\":9,\"method\":\"get_properties\",\"params\":["
		     "{\"did\":\"spk\",\"siid\":4,\"piid\":1}]}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || !cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(r, "result"), 0), "value"))) {
		printf("FAIL get after mute\n");
		return 1;
	}
	cJSON_Delete(r);
	if (mic_changed) { printf("FAIL get triggered change flag\n"); return 1; }

	/* action input follows the stock object form {"piid":1,"value":bool} */
	if (send_req("{\"id\":10,\"method\":\"action\",\"params\":{\"did\":\"spk\",\"siid\":4,\"aiid\":1,"
		     "\"in\":[{\"piid\":1,\"value\":false}]}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "local.micmute") ||
	    !cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "mute"))) {
		printf("FAIL action unmute notification\n");
		return 1;
	}
	cJSON_Delete(r);
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "code")) != 0 ||
	    !cJSON_IsArray(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "out"))) {
		printf("FAIL action reply\n");
		return 1;
	}
	cJSON_Delete(r);
	if (mic_muted) { printf("FAIL action did not unmute\n"); return 1; }
	mic_changed = 0;

	/* malformed or unsupported action does not change state */
	if (send_req("{\"id\":11,\"method\":\"action\",\"params\":{\"siid\":4,\"aiid\":1,"
		     "\"in\":[{\"piid\":2,\"value\":true}]}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "code")) != -4006) {
		printf("FAIL bad piid action\n");
		return 1;
	}
	cJSON_Delete(r);
	if (mic_muted) { printf("FAIL bad action changed state\n"); return 1; }
	if (send_req("{\"id\":12,\"method\":\"action\",\"params\":{\"siid\":4,\"aiid\":1}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "code")) != -4006) {
		printf("FAIL missing action value\n");
		return 1;
	}
	cJSON_Delete(r);
	if (send_req("{\"id\":13,\"method\":\"action\",\"params\":{\"siid\":3,\"aiid\":1}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "code")) != -4003) {
		printf("FAIL wrong action\n");
		return 1;
	}
	cJSON_Delete(r);

	/* legacy cloud setter */
	if (send_req("{\"id\":14,\"method\":\"set_microphone_MicrophoneMute\",\"params\":[\"true\"]}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "local.micmute") ||
	    !cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "mute"))) {
		printf("FAIL legacy mute notification\n");
		return 1;
	}
	cJSON_Delete(r);
	r = read_msg();
	if (!r || !cJSON_IsArray(cJSON_GetObjectItem(r, "result")) ||
	    strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(cJSON_GetObjectItem(r, "result"), 0)), "ok")) {
		printf("FAIL legacy set reply\n");
		return 1;
	}
	cJSON_Delete(r);
	if (!mic_muted) { printf("FAIL legacy set state\n"); return 1; }
	mic_changed = 0;
	if (send_req("{\"id\":15,\"method\":\"set_microphone_MicrophoneMute\",\"params\":[\"maybe\"]}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")) != -5001) {
		printf("FAIL legacy invalid reply\n");
		return 1;
	}
	cJSON_Delete(r);
	if (send_req("{\"id\":16,\"method\":\"other\"}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code")) != -32601) {
		printf("FAIL unknown method reply\n");
		return 1;
	}
	cJSON_Delete(r);

	/* physical mute key notification toggles mute and reports it to miot */
	if (mic_muted) {
		if (send_req("{\"id\":20,\"method\":\"set_microphone_MicrophoneMute\",\"params\":[\"false\"]}", &srv, afe, &utt))
			return 1;
		for (int k = 0; k < 2; k++) { cJSON *x = read_msg(); cJSON_Delete(x); }
		mic_changed = 0;
	}
	if (send_req("{\"method\":\"local.mic_toggle\",\"params\":{}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "local.micmute") ||
	    !cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "mute")) || !mic_muted) {
		printf("FAIL mute key toggle on\n");
		return 1;
	}
	cJSON_Delete(r);
	if (send_req("{\"method\":\"local.mic_toggle\",\"params\":{}}", &srv, afe, &utt)) return 1;
	r = read_msg();
	if (!r || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r, "method")), "local.micmute") ||
	    !cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "mute")) || mic_muted) {
		printf("FAIL mute key toggle off\n");
		return 1;
	}
	cJSON_Delete(r);
	mic_changed = 0;

	/* no-id notifications from miot are ignored silently */
	if (send_req("{\"method\":\"local.status\",\"params\":\"cloud_online\"}", &srv, afe, &utt)) return 1;
	if (!expect_no_msg()) { printf("FAIL no-id notification reply\n"); return 1; }

	MB.fd = -1;
	afe_free(afe);
	return 0;
}

int main(void)
{
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) return 2;
	int rc = test_bus();
	close(sv[0]);
	close(sv[1]);
	if (rc) return 1;
	puts("audiod bus tests passed");
	return 0;
}
