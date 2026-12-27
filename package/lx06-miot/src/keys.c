#define _GNU_SOURCE
#include "keys.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int find_adc_keys(char *out, size_t n)
{
	for (int i = 0; i < 64; i++) {
		char p[128], name[64];
		snprintf(p, sizeof p, "/sys/class/input/event%d/device/name", i);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (!fgets(name, sizeof name, f)) { fclose(f); continue; }
		fclose(f);
		name[strcspn(name, "\r\n")] = 0;
		if (strcmp(name, "adc-keys")) continue;
		snprintf(out, n, "/dev/input/event%d", i);
		return 0;
	}
	return -1;
}

int keys_open(const char *spec)
{
	char path[128];
	if (!spec || !*spec) spec = "auto";
	if (!strcmp(spec, "none")) return -1;
	if (!strcmp(spec, "auto")) {
		if (find_adc_keys(path, sizeof path)) return -1;
	} else {
		snprintf(path, sizeof path, "%s", spec);
	}
	return open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

int keys_read(int fd, struct key_event *ev, int max)
{
	int count = 0;
	if (fd < 0 || max <= 0) return 0;
	while (count < max) {
		struct input_event in;
		ssize_t r = read(fd, &in, sizeof in);
		if (r < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) break;
			return count ? count : -1;
		}
		if (r == 0) break;
		if ((size_t)r != sizeof in) {
			/* evdev delivers whole records; treat a short read as a lost/synthetic stream */
			return count ? count : -1;
		}
		if (in.type != EV_KEY || in.value == 2) continue;
		int key = 0;
		switch (in.code) {
		case KEY_VOLUMEUP: key = LX_KEY_VOLUP; break;
		case KEY_VOLUMEDOWN: key = LX_KEY_VOLDOWN; break;
		case KEY_PLAYPAUSE: key = LX_KEY_PLAY; break;
		case KEY_MICMUTE: key = LX_KEY_MUTE; break;
		default: break;
		}
		ev[count].key = key;
		ev[count].pressed = in.value != 0;
		ev[count].code = in.code;
		count++;
	}
	return count;
}
