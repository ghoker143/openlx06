#pragma once
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define BIND_KEEP_S 3600

/* Without an RTC a first-time setup can write bind.pending in 1970. Cloud login
 * waits for NTP, so only a clock tied to this boot can age such a file. */
static inline int bind_clock(char id[37], time_t *uptime)
{
	struct timespec ts;
	FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
	if (!f) return -1;
	size_t n = fread(id, 1, 36, f);
	fclose(f);
	if (n != 36 || clock_gettime(CLOCK_BOOTTIME, &ts)) return -1;
	id[36] = 0;
	*uptime = ts.tv_sec;
	return 0;
}

static inline void bind_stamp(cJSON *b, time_t now)
{
	char id[37];
	time_t uptime;
	if (now >= 1735689600 || bind_clock(id, &uptime)) return;
	cJSON_AddStringToObject(b, "boot_id", id);
	cJSON_AddNumberToObject(b, "boot_seconds", (double)uptime);
}

static inline int bind_fresh(const cJSON *b, time_t mtime, time_t now)
{
	const char *saved = cJSON_GetStringValue(cJSON_GetObjectItem(b, "boot_id"));
	if (!saved) return mtime <= now && now - mtime <= BIND_KEEP_S;
	char id[37];
	time_t uptime;
	if (bind_clock(id, &uptime) || strcmp(id, saved)) return 0;
	double start = cJSON_GetNumberValue(cJSON_GetObjectItem(b, "boot_seconds"));
	return start >= 0 && start <= uptime && uptime - start <= BIND_KEEP_S;
}
