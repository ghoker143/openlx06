/* Xiaomi's mina push channel (the stock messagingagent): how the Mi Home / Xiaoai apps reach the speaker for
 * its own settings (volume, sleep mode, ...), see mina.c. */
#pragma once
#include <cjson/cJSON.h>
#include <poll.h>
#include <sys/types.h>

struct config;
struct mina;
struct mina_req;

struct mina_cb {
	void *ctx;
	/* an app request, the stock "/internal/ubus" call: path (ubus object), method, message (JSON object, may
	 * be empty); answer with mina_respond(), now or later */
	void (*ubus)(void *ctx, struct mina_req *r, const char *path, const char *method, cJSON *message);
};

/* cfg must outlive the channel. NULL if there is no identity (mina.identity: device_id, channel_secret, broker_host, broker_port) */
struct mina *mina_new(const struct config *cfg, const struct mina_cb *cb);
void mina_free(struct mina *m);
/* Ask for the names and rooms of dids (minareg.h, mina_places) in a child process: its pid, and in *fd a pipe with
 * the JSON until EOF (nothing on failure). -1: unbound, or no process */
pid_t mina_places_start(const struct mina *m, const char *dids, int *fd);
int mina_online(const struct mina *m);
int mina_pollfd(struct mina *m, struct pollfd *p);
void mina_handle(struct mina *m, const struct pollfd *p);
int mina_timeout_ms(const struct mina *m);
void mina_tick(struct mina *m);
/* answer a ubus request: code 0 + result (the ubus reply object, taken over; NULL = none) or an error code
 * (900 = the ubus call failed); frees r */
void mina_respond(struct mina *m, struct mina_req *r, int code, cJSON *result);
