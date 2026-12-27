#include "net.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

void net_nonblock(int fd, int on)
{
	int f = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK);
}

int net_connect_tcp(const char *host, const char *port, int timeout_ms)
{
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res, *ai;
	if (getaddrinfo(host, port, &hints, &res)) return -1;
	int fd = -1;
	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
		if (fd < 0) continue;
		if (!connect(fd, ai->ai_addr, ai->ai_addrlen)) break;
		if (errno == EINPROGRESS) {
			struct pollfd p = { .fd = fd, .events = POLLOUT };
			int err = 0;
			socklen_t l = sizeof err;
			if (poll(&p, 1, timeout_ms) == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) && !err) break;
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd >= 0) {
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		net_nonblock(fd, 0);
	}
	return fd;
}

int net_connect_unix(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof a.sun_path) return -1;
	strcpy(a.sun_path, path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
	return fd;
}

int net_connect_url(const char *url, int timeout_ms)
{
	int fd;
	if (!strncmp(url, "unix://", 7)) {
		fd = net_connect_unix(url + 7);
	} else {
		if (!strncmp(url, "tcp://", 6)) url += 6;
		char host[256];
		const char *c = strrchr(url, ':');
		if (!c || (size_t)(c - url) >= sizeof host) return -1;
		memcpy(host, url, c - url);
		host[c - url] = 0;
		char *h = host;
		if (*h == '[') { h++; h[strlen(h) - 1] = 0; }	/* [v6]:port */
		fd = net_connect_tcp(h, c + 1, timeout_ms);
	}
	if (fd < 0) fprintf(stderr, "connect %s: %s\n", url, strerror(errno));
	else net_nonblock(fd, 1);
	return fd;
}

int net_write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	while (len) {
		ssize_t r = send(fd, p, len, MSG_NOSIGNAL);
		if (r < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN) {
				struct pollfd pf = { .fd = fd, .events = POLLOUT };
				if (poll(&pf, 1, 5000) <= 0) return -1;
				continue;
			}
			return -1;
		}
		p += r;
		len -= r;
	}
	return 0;
}
