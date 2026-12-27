/* Persistent session with Xiaomi's device cloud ("OT", the stock miio_client's ots_* part), see cloud.c. */
#pragma once
#include <poll.h>

struct config;
struct cloud;

struct cloud_cb {
	void *ctx;
	void (*online)(void *ctx);
	void (*offline)(void *ctx);
	/* a JSON message from the cloud: a reply to one of our requests ({"id","result"|"error"}) or a request
	 * ({"id","method","params"}) to be answered with cloud_reply(seq) */
	void (*message)(void *ctx, unsigned seq, const char *json);
};

struct cloud *cloud_new(const struct config *cfg, const struct cloud_cb *cb);
void cloud_free(struct cloud *c);
int cloud_online(const struct cloud *c);
const char *cloud_did(const struct cloud *c);
const char *cloud_model(const struct cloud *c);
/* poll integration: at most one fd; timeout until the next keepalive / reconnect */
int cloud_pollfd(struct cloud *c, struct pollfd *p);
void cloud_handle(struct cloud *c, const struct pollfd *p);
int cloud_timeout_ms(const struct cloud *c);
void cloud_tick(struct cloud *c);
/* JSON request (needs a unique "id") / reply to a cloud request; 0 or -1 (offline, write error) */
int cloud_request(struct cloud *c, const char *json);
int cloud_reply(struct cloud *c, unsigned seq, const char *json);
/* the cloud changed the keepalive interval (miIO.dyna_params) */
void cloud_set_keepalive(struct cloud *c, int seconds);
