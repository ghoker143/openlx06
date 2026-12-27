#include <assert.h>
#include <time.h>

static time_t elapsed = 120;
static int boot_time(clockid_t clock, struct timespec *ts)
{
	assert(clock == CLOCK_BOOTTIME);
	ts->tv_sec = elapsed;
	return 0;
}

#define clock_gettime boot_time
#include "pending.h"
#undef clock_gettime

int main(void)
{
	const time_t synced = 1800000000;
	cJSON *b = cJSON_CreateObject();
	bind_stamp(b, 120);
	char *text = cJSON_PrintUnformatted(b);
	cJSON_Delete(b);
	b = cJSON_Parse(text);
	cJSON_free(text);
	/* The router came up, NTP stepped the clock, and miot restarted. */
	elapsed += 10;
	assert(bind_fresh(b, 120, synced));
	elapsed += 3600;
	assert(!bind_fresh(b, 120, synced + 3600));
	elapsed = 150;
	cJSON_SetValuestring(cJSON_GetObjectItem(b, "boot_id"), "another-boot");
	assert(!bind_fresh(b, 120, synced));
	cJSON_Delete(b);

	/* A normal rebind after NTP keeps the existing file format and wall-clock expiry. */
	b = cJSON_CreateObject();
	bind_stamp(b, synced);
	assert(!cJSON_GetObjectItem(b, "boot_id"));
	assert(bind_fresh(b, synced, synced + 3600));
	assert(!bind_fresh(b, synced, synced + 3601));
	assert(!bind_fresh(b, 120, synced));
	cJSON_Delete(b);
	puts("pending bind clock tests passed");
	return 0;
}
