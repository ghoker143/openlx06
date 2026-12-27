#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/keys.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static void put(int fd, int type, int code, int value)
{
	struct input_event ev;
	memset(&ev, 0, sizeof ev);
	ev.type = (unsigned short)type;
	ev.code = (unsigned short)code;
	ev.value = value;
	if (write(fd, &ev, sizeof ev) != (ssize_t)sizeof ev) _exit(2);
}

static int test_parse(void)
{
	char path[] = "/tmp/lx06-keys-test-XXXXXX";
	int w = mkstemp(path);
	CHECK(w >= 0);
	put(w, EV_KEY, KEY_VOLUMEUP, 1);
	put(w, EV_SYN, SYN_REPORT, 0);
	put(w, EV_KEY, KEY_VOLUMEUP, 0);
	put(w, EV_KEY, KEY_VOLUMEDOWN, 1);
	put(w, EV_KEY, KEY_VOLUMEDOWN, 2);	/* autorepeat is ignored */
	put(w, EV_KEY, KEY_PLAYPAUSE, 1);
	put(w, EV_KEY, KEY_MICMUTE, 1);
	put(w, EV_KEY, KEY_HOME, 1);		/* unknown key is ignored */
	put(w, EV_REL, REL_X, 1);
	close(w);

	int fd = keys_open(path);
	CHECK(fd >= 0);
	struct key_event ev[16];
	int n = keys_read(fd, ev, 16);
	CHECK(n == 6);
	CHECK(ev[0].key == LX_KEY_VOLUP && ev[0].pressed == 1 && ev[0].code == KEY_VOLUMEUP);
	CHECK(ev[1].key == LX_KEY_VOLUP && ev[1].pressed == 0);
	CHECK(ev[2].key == LX_KEY_VOLDOWN && ev[2].pressed == 1);
	CHECK(ev[3].key == LX_KEY_PLAY && ev[3].pressed == 1 && ev[3].code == KEY_PLAYPAUSE);
	CHECK(ev[4].key == LX_KEY_MUTE && ev[4].pressed == 1 && ev[4].code == KEY_MICMUTE);
	CHECK(ev[5].key == 0 && ev[5].code == KEY_HOME);
	CHECK(keys_read(fd, ev, 16) == 0);
	close(fd);
	unlink(path);
	CHECK(keys_open("none") == -1);
	return 0;
}

int main(void)
{
	if (test_parse()) return 1;
	puts("keys tests passed");
	return 0;
}
