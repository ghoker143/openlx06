/* Reuse one player for consecutive cloud replies. Check what reaches the
 * mixer socket, including the end-of-stream and played-out handshake. */
#include "play.h"
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	assert(argc == 2);
	alarm(8);
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	assert(strlen(argv[1]) < sizeof addr.sun_path);
	strcpy(addr.sun_path, argv[1]);
	int srv = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	assert(srv >= 0 && bind(srv, (struct sockaddr *)&addr, sizeof addr) == 0);
	assert(listen(srv, 1) == 0);
	struct player *p = player_new(addr.sun_path, "voice");
	assert(p);
	int fd = accept(srv, NULL, NULL);
	assert(fd >= 0);
	unlink(addr.sun_path);
	close(srv);
	uint8_t buf[20000];
	assert(recv(fd, buf, sizeof buf, 0) > 0 && buf[0] == 'H');
	/* MPEG-2 Layer III, 48 kbps, 24 kHz mono. Zero side information encodes silence. */
	const uint8_t frame[144] = { 0xff, 0xf3, 0x64, 0xc0 };
	uint32_t rate = 0;
	for (int turn = 0; turn < 3; turn++) {
		for (int i = 0; i < 8; i++) {
			player_mp3(p, frame, 19);
			player_mp3(p, frame + 19, sizeof frame - 19);
		}
		player_end(p);
		assert(player_busy(p));
		size_t samples = 0;
		for (;;) {
			ssize_t n = recv(fd, buf, sizeof buf, 0);
			assert(n > 0);
			if (buf[0] == 'E') {
				assert(n == 5 && samples == 8 * 576);
				buf[0] = 'D';
				assert(send(fd, buf, 5, 0) == 5);
				break;
			}
			if (buf[0] == 'F') {
				assert(n == 6 && buf[5] == 1);
				memcpy(&rate, buf + 1, sizeof rate);
			} else {
				assert(buf[0] == 'P' && rate == 24000 && n % 2 == 1);
				samples += (size_t)(n - 1) / 2;
			}
		}
		struct pollfd done = { .fd = player_fd(p), .events = POLLIN };
		assert(poll(&done, 1, 1000) == 1);
		player_ack(p);
		assert(!player_busy(p));
	}
	player_free(p);
	close(fd);
	puts("consecutive MP3 playback tests passed");
	return 0;
}
