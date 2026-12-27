/* The speaker's own MIoT properties served natively by lx06-miot (device.c). */
#pragma once
#include <cjson/cJSON.h>
#include <time.h>

struct config;
struct device;

struct device *device_new(const struct config *cfg);
void device_free(struct device *d);
int device_native(int siid, int piid);
/* 0 or a MIoT error code (-4003 unsupported, -4005 bad value) */
int device_get(struct device *d, int siid, int piid, cJSON **value);
int device_set(struct device *d, int siid, int piid, const cJSON *value);
cJSON *device_props(const struct device *d);
/* legacy miIO methods of the Mi Home plugin: get_prop and set_<name>; set returns 0, -1 (not a legacy setter)
 * or -2 (bad value); *changed gets the props to report */
cJSON *device_get_prop(const struct device *d, const cJSON *names);
int device_set_legacy(struct device *d, const char *method, const cJSON *params, cJSON **changed);
/* the apps' settings over the mina channel: volume, sleep mode ("night"/"normal") and the night-mode schedule
 * {"total","light","volume": "night"|"normal", "start","stop": "HH:MM"}; setters return 0 or -1 (bad value).
 * Setters update the requested config only; call device_tick() to recompute effective state and apply volume. */
int device_volume(const struct device *d);
int device_sleep(const struct device *d);
cJSON *device_nightmode(const struct device *d);
int device_sleep_mode(struct device *d, const char *value);
int device_nightmode_set(struct device *d, const cJSON *msg);
/* recompute schedule/effective light/volume; bitmask 1=total, 2=light, 4=volume changed */
int device_tick(struct device *d, time_t now);
/* status + effective current fields for local services */
cJSON *device_nightmode_full(const struct device *d);
/* audiod owns the real microphone mute; miot only caches it for legacy get_prop */
int device_micmute(const struct device *d);
void device_micmute_cache(struct device *d, int muted);
