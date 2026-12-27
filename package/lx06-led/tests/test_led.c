#define main led_main
#include "../src/led.c"
#undef main
#include <assert.h>

static void send_command(const char *s)
{
	char line[80];
	snprintf(line, sizeof line, "%s", s);
	command(line);
}

int main(void)
{
	struct rgb f[N];
	send_command("wake 60");
	send_command("state listening");
	double t = st.voice_t;
	render(f, t + 1);
	assert(f[6].b == HIGH.b && f[0].b == BASE.b);
	assert(poll_timeout(t + 1) == 15000);
	/* The direction must expire even under a higher-priority layer. */
	send_command("mute 1");
	render(f, t + 16);
	assert(f[0].r == 200);
	send_command("mute 0");
	render(f, t + 17);
	assert(f[6].b == 0 && poll_timeout(t + 17) == -1);

	send_command("wake 60");
	send_command("capture-end");
	render(f, now());
	assert(f[6].b == 0);
	send_command("state thinking");
	send_command("capture-end");
	render(f, st.voice_t + 1);
	assert(f[0].b != 0 && poll_timeout(st.voice_t + 1) == FRAME_MS);
	send_command("state speaking");
	send_command("capture-end");
	render(f, st.voice_t + 20);
	assert(f[0].g > 0 && f[0].g == f[6].g);
	int speaking_g = f[0].g;
	send_command("mute 1");
	send_command("setup 1");
	send_command("night 1");
	render(f, st.voice_t + 20);
	assert(f[0].g < speaking_g);
	send_command("mute 0");
	send_command("setup 0");
	send_command("night 0");
	send_command("state executing");
	render(f, st.voice_t + .1);
	assert(animating(st.voice_t + .1) && poll_timeout(st.voice_t + .1) == FRAME_MS);
	send_command("state confirm");
	render(f, st.voice_t + .3);
	assert(f[0].r == AMBER.r && f[0].g == AMBER.g && f[0].b == AMBER.b);
	render(f, st.voice_t + .6);
	assert(f[0].r > 0 && f[0].r < AMBER.r && f[0].b == 0);
	assert(poll_timeout(st.voice_t + .6) == FRAME_MS);
	send_command("state error");
	render(f, st.voice_t + .1);
	assert(f[0].r == RED.r && f[0].g == 0 && f[0].b == 0);
	render(f, st.voice_t + .3);
	assert(f[0].r == 0 && f[0].g == 0 && f[0].b == 0);
	render(f, st.voice_t + .6);
	assert(f[0].r == RED.r);
	send_command("state idle");
	send_command("mute 0");
	send_command("setup 0");
	send_command("night 0");
	render(f, st.voice_t + .01);
	assert(f[0].r == 0 && f[0].g == 0 && f[0].b == 0);
	/* boot: lowest layer, ends by itself */
	send_command("boot 1");
	render(f, st.boot_t + 1);
	assert(f[10].b == BASE.b && f[11].b == 0 && poll_timeout(st.boot_t + 1) == FRAME_MS);
	send_command("state thinking");
	render(f, st.voice_t);
	assert(f[st.pos].b == HIGH.b);
	send_command("state idle");
	send_command("boot 2");
	render(f, st.boot_t + 0.85);
	assert(f[0].g == 162);
	render(f, st.boot_t + BOOT_LIMIT);
	assert(!st.boot && f[0].g == 0 && poll_timeout(st.boot_t + BOOT_LIMIT) == -1);
	send_command("boot 1");
	send_command("boot 0");
	render(f, now());
	assert(f[0].b == 0 && poll_timeout(now()) == -1);
	puts("LED capture lifecycle and status tests passed");
	return 0;
}
