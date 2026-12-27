#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <cjson/cJSON.h>
#include "../../lx06-assistant/src/backend.h"
#include "../src/device.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static char dir[256], conf_path[320], state_path[320];


static void write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	if (!f) { perror(path); exit(2); }
	fputs(text, f);
	fclose(f);
}

static time_t at(int mon, int day, int h, int m)
{
	struct tm tm = { .tm_year = 2026 - 1900, .tm_mon = mon - 1, .tm_mday = day,
			 .tm_hour = h, .tm_min = m, .tm_isdst = -1 };
	return mktime(&tm);
}

static const char *nm_str(const cJSON *j, const char *key)
{
	return cJSON_GetStringValue(cJSON_GetObjectItem(j, key));
}

static int get_num(struct device *d, int siid, int piid, int want)
{
	cJSON *v = NULL;
	int rc = device_get(d, siid, piid, &v);
	int ok = rc == 0 && cJSON_IsNumber(v) && (int)cJSON_GetNumberValue(v) == want;
	cJSON_Delete(v);
	return ok;
}

static int get_bool(struct device *d, int siid, int piid, int want)
{
	cJSON *v = NULL;
	int rc = device_get(d, siid, piid, &v);
	int ok = rc == 0 && cJSON_IsBool(v) && cJSON_IsTrue(v) == (want != 0);
	cJSON_Delete(v);
	return ok;
}

static int expect_full(struct device *d, const char *total, const char *light, const char *vol, int volume)
{
	cJSON *j = device_nightmode_full(d);
	int ok = nm_str(j, "current_total") && !strcmp(nm_str(j, "current_total"), total) &&
		 nm_str(j, "current_light") && !strcmp(nm_str(j, "current_light"), light) &&
		 nm_str(j, "current_volume") && !strcmp(nm_str(j, "current_volume"), vol) &&
		 cJSON_GetNumberValue(cJSON_GetObjectItem(j, "volume_now")) == volume;
	if (!ok) {
		char *s = cJSON_PrintUnformatted(j);
		printf("full mismatch: %s\n", s ? s : "(null)");
		free(s);
	}
	cJSON_Delete(j);
	return ok;
}

static int test_schedule_volume_manual(void)
{
	char st[1024];
	snprintf(st, sizeof st,
		 "volume = 80\nmute = 0\nrate = 0\nmicmute = 0\nsleep = 0\nsleep_manual = 0\n"
		 "day_volume = 80\nnight_volume = 20\nnm_total = night\nnm_light = night\nnm_volume = night\n"
		 "nm_start = 00:00\nnm_stop = 00:00\n");
	write_text(state_path, st);
	struct config *cfg = config_load(conf_path);
	CHECK(cfg != NULL);
	struct device *d = device_new(cfg);
	CHECK(d != NULL);
	CHECK(expect_full(d, "normal", "normal", "normal", 80));
	CHECK(device_native(2, 1) && device_native(7, 3) && device_native(9, 1) && device_native(9, 2));
	CHECK(!device_native(4, 1) && !device_native(3, 1) && !device_native(7, 4));

	cJSON *msg = cJSON_Parse("{\"total\":\"night\",\"light\":\"night\",\"volume\":\"night\","
				 "\"start\":\"22:00\",\"stop\":\"06:00\"}");
	CHECK(device_nightmode_set(d, msg) == 0);
	cJSON_Delete(msg);
	CHECK(device_tick(d, at(1, 1, 12, 0)) == 0);
	CHECK(expect_full(d, "normal", "normal", "normal", 80));

	CHECK(device_tick(d, at(1, 1, 21, 59)) == 0);
	CHECK(expect_full(d, "normal", "normal", "normal", 80));
	CHECK(device_tick(d, at(1, 1, 22, 0)) == 7);
	CHECK(expect_full(d, "night", "night", "night", 20));
	CHECK(get_num(d, 2, 1, 20));
	CHECK(device_tick(d, at(1, 1, 23, 0)) == 0);
	CHECK(device_tick(d, at(1, 2, 5, 59)) == 0);
	CHECK(expect_full(d, "night", "night", "night", 20));
	/* stop is exclusive */
	CHECK(device_tick(d, at(1, 2, 6, 0)) == 7);
	CHECK(expect_full(d, "normal", "normal", "normal", 80));
	CHECK(get_num(d, 2, 1, 80));

	/* volume changed at night updates night volume; day change updates day volume */
	CHECK(device_tick(d, at(1, 2, 22, 0)) == 7);
	CHECK(device_set(d, 2, 1, cJSON_CreateNumber(30)) == 0);
	CHECK(get_num(d, 2, 1, 30));
	CHECK(device_tick(d, at(1, 2, 22, 1)) == 0);
	CHECK(get_num(d, 2, 1, 30));
	CHECK(device_tick(d, at(1, 3, 12, 0)) == 7);
	CHECK(get_num(d, 2, 1, 80));
	CHECK(device_set(d, 2, 1, cJSON_CreateNumber(50)) == 0);
	CHECK(device_tick(d, at(1, 3, 22, 0)) == 7);
	CHECK(get_num(d, 2, 1, 30));
	CHECK(device_tick(d, at(1, 4, 12, 0)) == 7);
	CHECK(get_num(d, 2, 1, 50));

	/* 7.3 manual sleep overrides the schedule until the window changes */
	CHECK(device_set(d, 7, 3, cJSON_CreateBool(1)) == 0);
	CHECK(get_bool(d, 7, 3, 1));
	CHECK(device_tick(d, at(1, 4, 12, 5)) == 7);
	CHECK(expect_full(d, "night", "night", "night", 30));
	CHECK(device_tick(d, at(1, 4, 13, 0)) == 0);
	CHECK(expect_full(d, "night", "night", "night", 30));
	CHECK(device_tick(d, at(1, 4, 22, 0)) == 0);	/* window changes, manual flag cleared */
	CHECK(expect_full(d, "night", "night", "night", 30));
	CHECK(device_tick(d, at(1, 5, 6, 0)) == 7);
	CHECK(expect_full(d, "normal", "normal", "normal", 50));
	CHECK(get_bool(d, 7, 3, 0));

	/* no-disturb total and light/volume options are independent */
	msg = cJSON_Parse("{\"total\":\"night\",\"light\":\"normal\",\"volume\":\"night\"}");
	CHECK(device_nightmode_set(d, msg) == 0);
	cJSON_Delete(msg);
	CHECK(device_tick(d, at(1, 5, 22, 0)) == 5);	/* total + volume, light stays normal */
	CHECK(expect_full(d, "night", "normal", "night", 30));
	CHECK(get_bool(d, 9, 1, 1));
	cJSON *v = NULL;
	CHECK(device_get(d, 9, 2, &v) == 0);
	CHECK(cJSON_IsString(v) && !strcmp(v->valuestring, "22:00-06:00"));
	cJSON_Delete(v);
	CHECK(device_set(d, 9, 1, cJSON_CreateBool(0)) == 0);
	CHECK(device_tick(d, at(1, 5, 23, 0)) == 5);
	CHECK(expect_full(d, "normal", "normal", "normal", 50));
	CHECK(device_tick(d, at(1, 6, 12, 0)) == 0);

	/* legacy setters share the same state */
	msg = cJSON_Parse("[\"true\"]");
	cJSON *changed = NULL;
	CHECK(device_set_legacy(d, "set_IntelligentSpeaker_SleepMode", msg, &changed) == 0);
	CHECK(changed && cJSON_IsTrue(cJSON_GetObjectItem(changed, "IntelligentSpeaker_SleepMode")));
	cJSON_Delete(changed);
	cJSON_Delete(msg);
	CHECK(device_tick(d, at(1, 6, 12, 5)) == 5);
	CHECK(expect_full(d, "night", "normal", "night", 30));
	CHECK(device_sleep_mode(d, "normal") == 0);
	CHECK(device_tick(d, at(1, 6, 12, 10)) == 5);
	CHECK(expect_full(d, "normal", "normal", "normal", 50));

	msg = cJSON_Parse("[\"true\"]");
	CHECK(device_set_legacy(d, "set_NoDisturb_NoDisturbSwitch", msg, &changed) == 0);
	CHECK(changed && cJSON_IsTrue(cJSON_GetObjectItem(changed, "NoDisturb_NoDisturbSwitch")));
	cJSON_Delete(changed);
	cJSON_Delete(msg);
	CHECK(device_tick(d, at(1, 7, 23, 0)) == 5);	/* total+volume; light remains normal */
	CHECK(expect_full(d, "night", "normal", "night", 30));
	CHECK(device_set_legacy(d, "set_NoDisturb_EnableTimePeriod",
				cJSON_Parse("[\"23:30-07:15\"]"), &changed) == 0);
	cJSON_Delete(changed);
	CHECK(device_get(d, 9, 2, &v) == 0);
	CHECK(cJSON_IsString(v) && !strcmp(v->valuestring, "23:30-07:15"));
	cJSON_Delete(v);
	CHECK(device_tick(d, at(1, 7, 23, 15)) == 5);	/* 23:15 is outside the new 23:30-07:15 window */
	CHECK(expect_full(d, "normal", "normal", "normal", 50));
	CHECK(device_tick(d, at(1, 7, 23, 45)) == 5);
	CHECK(expect_full(d, "night", "normal", "night", 30));

	/* validation and errors */
	CHECK(device_get(d, 3, 1, &v) == -4003);
	CHECK(device_set(d, 3, 1, cJSON_CreateNumber(1)) == -4003);
	CHECK(device_set(d, 2, 1, cJSON_CreateNumber(101)) == -4005);
	CHECK(device_set(d, 9, 2, cJSON_CreateString("bad")) == -4005);
	msg = cJSON_Parse("{\"total\":\"bogus\"}");
	CHECK(device_nightmode_set(d, msg) != 0);
	cJSON_Delete(msg);
	CHECK(device_get(d, 9, 1, &v) == 0 && cJSON_IsTrue(v));
	cJSON_Delete(v);
	/* restore a known schedule before the persistence check */
	msg = cJSON_Parse("{\"total\":\"night\",\"light\":\"night\",\"volume\":\"night\","
			  "\"start\":\"22:00\",\"stop\":\"06:00\"}");
	CHECK(device_nightmode_set(d, msg) == 0);
	cJSON_Delete(msg);
	device_micmute_cache(d, 1);
	CHECK(device_micmute(d) == 1);
	CHECK(get_bool(d, 4, 1, 1));
	device_free(d);

	/* state survives a restart */
	struct device *d2 = device_new(cfg);
	CHECK(d2 != NULL);
	CHECK(device_micmute(d2) == 1);
	CHECK(get_bool(d2, 4, 1, 1));
	msg = cJSON_Parse("[\"40\"]");
	CHECK(device_set_legacy(d2, "set_speaker_SpeakerVolume", msg, NULL) == 0);
	cJSON_Delete(msg);
	CHECK(device_set_legacy(d2, "set_speaker_up", NULL, NULL) == 0);
	CHECK(device_volume(d2) == 50);
	CHECK(device_set_legacy(d2, "set_speaker_down", NULL, NULL) == 0);
	CHECK(device_volume(d2) == 40);
	msg = cJSON_Parse("[\"4294967296\"]");
	CHECK(device_set_legacy(d2, "set_speaker_SpeakerVolume", msg, NULL) == -2);
	cJSON_Delete(msg);
	CHECK(device_set(d2, 2, 1, &(cJSON){ .type = cJSON_Number, .valuedouble = 55 }) == 0);
	msg = cJSON_Parse("[true]");
	CHECK(device_set_legacy(d2, "set_speaker_SpeakerMute", msg, NULL) == 0);
	cJSON_Delete(msg);
	msg = cJSON_Parse("[false]");
	CHECK(device_set_legacy(d2, "set_speaker_SpeakerMute", msg, NULL) == 0);
	CHECK(get_bool(d2, 2, 2, 0));
	cJSON_Delete(msg);
	CHECK(device_get(d2, 9, 2, &v) == 0);
	CHECK(cJSON_IsString(v) && !strcmp(v->valuestring, "22:00-06:00"));
	cJSON_Delete(v);
	device_free(d2);
	config_free(cfg);
	return 0;
}

int main(void)
{
	/* device_new's ALSA mixer probe is expected to fail on the build host */
	if (!freopen("/dev/null", "w", stderr)) return 2;
	setenv("TZ", "UTC", 1);
	tzset();
	snprintf(dir, sizeof dir, "%s/lx06-device-test-%ld", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp",
		 (long)getpid());
	if (mkdir(dir, 0700) && access(dir, F_OK)) { printf("cannot create %s\n", dir); return 2; }
	snprintf(conf_path, sizeof conf_path, "%s/miot.conf", dir);
	snprintf(state_path, sizeof state_path, "%s/miot.state", dir);
	char conf[1024];
	snprintf(conf, sizeof conf, "miot.state_file = %s\naivs.identity = %s/none\nmiot.volume = 80\n",
		 state_path, dir);
	write_text(conf_path, conf);
	int rc = test_schedule_volume_manual();
	unlink(conf_path);
	unlink(state_path);
	rmdir(dir);
	if (rc) return 1;
	puts("device tests passed");
	return 0;
}
