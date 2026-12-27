#define main sound_main
#include "../src/sound.c"
#undef main
#include <assert.h>

static const float DUCK = 0.125f;

static void add(int slot, int cls)
{
	struct src *s = calloc(1, sizeof *s);
	assert(s);
	s->fd = -1;
	s->cls = cls;
	s->rate = RATE;
	s->ch = CH;
	s->gain = 1;
	s->level = 1;
	cli[slot] = s;
}

static int peer[MAXCLI];

static void media(int slot, int cls, int live)
{
	int sv[2];
	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv));
	add(slot, cls);
	cli[slot]->fd = sv[0];
	cli[slot]->live = cli[slot]->primed = live;
	peer[slot] = sv[1];
}

static int told(int slot)
{
	char b = 0;
	return recv(peer[slot], &b, 1, 0) == 1 && b == 'X';
}

/* ms of sound (level 0: silence) from the sources in `from` (bit mask) */
static void sound(unsigned from, int level, int ms)
{
	static int16_t out[PERIOD * CH];
	int16_t x[2] = { (int16_t)level, 0 };
	for (int k = 0; k < ms / 10; k++) {
		for (int i = 0; i < MAXCLI; i++) {
			if (!cli[i] || !(from & 1u << i)) continue;
			if (content(cli[i])) listen_to(cli[i], x, 2);
			cli[i]->n = PERIOD;
			cli[i]->primed = 1;
		}
		mix(out, DUCK);
		total += PERIOD;
	}
}

static void gain(int slot, float want) { assert(fabsf(cli[slot]->gain - want) < 1e-3f); }

static void send_to(int slot, const char *p, size_t n)
{
	assert(send(peer[slot], p, n, 0) == (ssize_t)n);
	assert(!handle(cli[slot]));
}

int main(void)
{
	/* 0 music from the net, 1 phone, 2 aux, 3 alarm, 4 voice */
	media(0, C_MEDIA, 0);
	media(1, C_MEDIA, 1);
	media(2, C_AUX, 1);
	media(3, C_ALARM, 0);
	media(4, C_VOICE, 0);

	/* voice over alarm over the rest, and back */
	sound(1, 9000, 1000); gain(0, 1);
	sound(1 | 8, 9000, 1000); gain(0, DUCK); gain(3, 1);
	sound(1 | 8 | 16, 9000, 1000); gain(0, DUCK); gain(3, DUCK); gain(4, 1);
	sound(1, 9000, 1000); gain(0, 1);
	/* being listened to counts as voice, without any sound */
	send_to(4, "A\1", 2);
	sound(1, 9000, 1000); gain(0, DUCK);
	send_to(4, "A\0", 2);
	sound(1, 9000, 1000); gain(0, 1);

	/* a notification of the phone is mixed; its music takes over, and the other is told once */
	sound(1 | 2, 9000, 1000); gain(0, 1); gain(1, DUCK);
	sound(1, 9000, 3000); assert(!told(0) && !told(1));
	sound(1 | 2, 9000, 3000); gain(0, 0); gain(1, 1); assert(told(0) && !told(0));
	/* the phone stops: nothing comes back by itself */
	sound(1, 9000, 3000); gain(0, 0);
	cli[0]->paused = 1;
	sound(0, 0, 3000);
	/* until it resumes; then the phone, which may well play on, is out, short gaps included */
	sound(2, 9000, 1000);
	send_to(0, "R", 1);
	sound(1 | 2, 9000, 1000); gain(0, 1); gain(1, 0); assert(told(1) && !told(0));
	sound(1, 9000, 1000); sound(1 | 2, 9000, 3000); gain(1, 0);
	/* a real beginning, after silence */
	sound(1 | 2, 0, 0); sound(1, 9000, 2500); sound(1 | 2, 9000, 3000); gain(0, 0); gain(1, 1); assert(told(0));

	/* aux: ducked or ducking, by who began last, and nobody is told anything */
	sound(2 | 4, 9000, 1000); gain(1, DUCK); gain(2, 1); assert(!told(1));
	send_to(0, "R", 1);
	sound(1 | 4, 9000, 1000); gain(0, 1); gain(2, DUCK); assert(told(1) && !told(2));
	sound(4, 9000, 1000); gain(2, 1);
	/* a plugged but silent aux is not in the way */
	drop_src(2);
	media(2, C_AUX, 1);
	sound(1, 9000, 100);
	sound(4, 20, 3000); sound(1 | 4, 20, 100);
	for (int k = 0; k < 100; k++) { sound(4, 20, 10); sound(1, 9000, 10); }
	gain(0, 1); assert(!told(0));

	/* who leaves, leaves nothing behind */
	for (int i = 0; i < 5; i++) drop_src(i);
	media(1, C_MEDIA, 1);
	sound(2, 9000, 100);
	gain(1, 1);
	drop_src(1);
	for (int i = 0; i < 5; i++) close(peer[i]);
	puts("priority, attention, takeover and aux passed");
	return 0;
}
