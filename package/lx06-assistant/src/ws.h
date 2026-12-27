/* Minimal WebSocket client (RFC 6455) over TCP or TLS (OpenSSL), for the aivs backend.
 * Connecting is blocking (with a timeout); reading is non-blocking and driven by poll() on ws_fd(). */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct ws;

enum { WS_TEXT = 1, WS_BINARY = 2 };

struct ws_header { const char *name, *value; };

/* url: ws://host[:port]/path or wss://host[:port]/path. headers: NULL-terminated extra request headers.
 * ca_file: NULL for the system default store. Returns NULL on failure (reason on stderr). */
struct ws *ws_connect(const char *url, const struct ws_header *headers, const char *ca_file, int timeout_ms);
/* HTTP status of the last refused upgrade (e.g. 401), 0 if the last attempt did not get that far */
extern int ws_last_status;
void ws_close(struct ws *w);
int ws_fd(const struct ws *w);
int ws_send(struct ws *w, int type, const void *data, size_t len);
int ws_ping(struct ws *w);
/* Read what is available and deliver complete messages. Returns 0, or -1 when the connection is gone. */
int ws_read(struct ws *w, void (*on_msg)(void *ctx, int type, const uint8_t *data, size_t len), void *ctx);
