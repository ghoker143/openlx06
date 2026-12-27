/* Small socket helpers shared by the backends. */
#pragma once
#include <stddef.h>
#include <time.h>

/* "tcp://host:port", "host:port" or "unix:///path"; blocking connect with a timeout, returns a
 * non-blocking fd or -1. */
int net_connect_url(const char *url, int timeout_ms);
/* TCP connect to host:port with a timeout; returns a blocking fd or -1. */
int net_connect_tcp(const char *host, const char *port, int timeout_ms);
int net_connect_unix(const char *path);
/* write all of buf, waiting on a non-blocking fd (up to 5 s); 0 or -1 */
int net_write_all(int fd, const void *buf, size_t len);
void net_nonblock(int fd, int on);

/* There is no battery-backed clock: at boot it says 1970 until the network is up and NTP has answered. Before that a
 * connection cannot succeed (no route, or no valid certificate), and looking up a name blocks for seconds. */
#define NET_CLOCK_POLL_MS 500
static inline int net_clock_set(void) { return time(NULL) >= 1735689600; }	/* 2025 */
