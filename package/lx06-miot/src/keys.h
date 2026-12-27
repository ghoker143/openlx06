/* ADC keypad (4 physical buttons) reader for lx06-miot. */
#pragma once

enum {
	LX_KEY_VOLUP = 1,
	LX_KEY_VOLDOWN,
	LX_KEY_PLAY,
	LX_KEY_MUTE,
};

struct key_event {
	int key;	/* LX_KEY_* or 0 for an unmapped key */
	int pressed;
	unsigned code;	/* raw evdev key code */
};

/* spec: "auto" (find the input device named adc-keys), "none" (disabled), or an evdev path.
 * Returns an O_NONBLOCK fd, or -1 when unavailable. */
int keys_open(const char *spec);
/* Read pending events non-blocking; returns the number of events stored, or -1 if the fd is gone. */
int keys_read(int fd, struct key_event *ev, int max);
