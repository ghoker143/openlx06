#pragma once
#include <cjson/cJSON.h>
#include <stdint.h>

/* One SOCK_SEQPACKET message per <=100 ms of signed 16-bit audio. */
struct audio_packet {
	uint32_t rate;
	uint8_t channels;
	uint8_t data[1 + 4800 * 2 * 2]; /* lx06-sound 'P' packet */
};

void play_resources(int fd, const char *config, const cJSON *alert);
void play_reminder(int fd, const char *config, const char *text);
