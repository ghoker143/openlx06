#define main sound_main
#include "../src/sound.c"
#undef main
#include <assert.h>

/* Drive the packet handler and measure the actual mix, with the amp simulated. */
static void packet(int i, int fd, const char *msg, size_t n)
{
	assert(send(fd, msg, n, 0) == (ssize_t)n);
	assert(handle(cli[i]) == 0);
}

int main(void)
{
	hardware = 0;
	int peer[2];
	for (int i = 0; i < 2; i++) {
		int fd[2];
		assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fd));
		cli[i] = calloc(1, sizeof *cli[i]);
		cli[i]->fd = fd[0];
		cli[i]->volume = -1;
		cli[i]->gain = 1;
		peer[i] = fd[1];
	}
	packet(0, peer[0], "V\0", 2);
	const char h[] = "H{\"class\":\"alarm\",\"volume\":60}";
	packet(1, peer[1], h, sizeof h - 1);
	assert(applied == volume_raw(60));
	int16_t media[] = { 15000, 0 }, alarm[] = { 0, 10000 }, out[PERIOD * CH];
	ring_put(cli[0], media, 1);
	ring_put(cli[1], alarm, 1);
	mix(out, 1);
	assert(out[0] == 0 && out[1] == 10000);
	packet(0, peer[0], "V\x64", 2);
	assert(applied == volume_raw(100));
	ring_put(cli[0], media, 1);
	ring_put(cli[1], alarm, 1);
	mix(out, 1);
	assert(out[0] == 15000 && out[1] == lrint(10000 * pow(10, (volume_raw(60) - volume_raw(100)) / 20.0)));
	packet(0, peer[0], "V\x12", 2);
	assert(applied == volume_raw(60));
	drop_src(1);
	assert(applied == volume_raw(18) && cli[0]->level == 1);
	drop_src(0);
	close(peer[0]);
	close(peer[1]);
	puts("independent alarm volume passed");
}
