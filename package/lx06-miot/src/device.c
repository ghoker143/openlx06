/* The speaker's own MIoT properties that lx06-miot serves itself (the stock miio_helper's table at 0x3f8ec,
 * 9 entries {name, siid, piid, type, get, set}):
 *   1.5 device_sn (str, r)        2.1 volume (int 0..100)        2.2 speaker mute (bool)
 *   3.1 playing-state (int, r)    4.1 microphone mute (bool)     7.3 silent-execution (bool)
 *   7.4 audio-id (str, r)         9.1 no-disturb (bool)          9.2 enable-time-period (str)
 * Native here: 1.5, 2.1, 2.2, 7.3, 9.1, 9.2. The rest (and every action) belongs to the service that owns the
 * function (lx06-assistant, lx06-audiod) and is routed to it by siid when it registers; otherwise -4003, as
 * the stock helper answers unknown entries.
 *
 * Volume follows the stock curve (lx06-assistant/src/volume.h); mute writes 0. Settings persist in
 * miot.state_file.
 */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../../lx06-assistant/src/backend.h"
#include "../../lx06-assistant/src/volume.h"
#include "device.h"

struct device {
	char state_path[256];
	char sn[64];
	int volume, mute, rate, micmute;
	/* sleep mode / night mode (stock /data/etc/nightmode.cfg): "night"/"normal" each */
	int sleep, sleep_manual;
	int day_volume, night_volume;
	char nm_total[8], nm_light[8], nm_volume[8], nm_start[8], nm_stop[8];
	int eff_total, eff_light, eff_volume, in_window;
};

static int mixer_apply(const struct device *d);
static void save(const struct device *d);

static int parse_hhmm(const char *s, int *min)
{
	if (!s || strlen(s) < 5 || s[2] != ':' || s[0] < '0' || s[0] > '2' || s[1] < '0' || s[1] > '9' ||
	    s[3] < '0' || s[3] > '5' || s[4] < '0' || s[4] > '9') return -1;
	int h = (s[0] - '0') * 10 + (s[1] - '0'), m = (s[3] - '0') * 10 + (s[4] - '0');
	if (h > 23 || m > 59) return -1;
	*min = h * 60 + m;
	return 0;
}

static int night_window(const struct device *d, time_t now)
{
	int a, b;
	if (parse_hhmm(d->nm_start, &a) || parse_hhmm(d->nm_stop, &b)) return 0;
	if (a == b) return 0;
	struct tm tm;
	localtime_r(&now, &tm);
	int cur = tm.tm_hour * 60 + tm.tm_min;
	return a < b ? cur >= a && cur < b : cur >= a || cur < b;
}

static void compute_effective(struct device *d, int inwin)
{
	if (strcmp(d->nm_total, "night") || !inwin) {
		if (!d->sleep_manual) d->sleep = 0;
	} else if (!d->sleep_manual) {
		d->sleep = 1;
	}
	d->eff_total = d->sleep;
	d->eff_light = d->sleep && !strcmp(d->nm_light, "night");
	d->eff_volume = d->sleep && !strcmp(d->nm_volume, "night");
}

/* update schedule and effective modes; returns changed bits: 1 total, 2 light, 4 volume */
int device_tick(struct device *d, time_t now)
{
	int inwin = night_window(d, now);
	if (d->in_window >= 0 && inwin != d->in_window) d->sleep_manual = 0;
	d->in_window = inwin;
	int ot = d->eff_total, ol = d->eff_light, ov = d->eff_volume;
	compute_effective(d, inwin);
	int changed = (ot != d->eff_total ? 1 : 0) | (ol != d->eff_light ? 2 : 0) | (ov != d->eff_volume ? 4 : 0);
	if (ov != d->eff_volume) {
		if (d->eff_volume && d->volume > d->night_volume) d->volume = d->night_volume;
		else if (!d->eff_volume && d->volume < d->day_volume) d->volume = d->day_volume;
		mixer_apply(d);
	}
	if (changed) save(d);
	return changed;
}

static int mixer_apply(const struct device *d)
{
	/* sound knows which other sources need a different gain (notably alarms). */
	unsigned char msg[] = { 'V', d->mute ? 0 : d->volume };
	struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = "/run/lx06/sound.sock" };
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd >= 0) {
		int sent = !connect(fd, (struct sockaddr *)&addr, sizeof addr) &&
			   send(fd, msg, sizeof msg, MSG_NOSIGNAL) == sizeof msg;
		close(fd);
		if (sent) return 0;
	}
	/* Boot or an image without lx06-sound. */
	snd_ctl_t *ctl;
	snd_ctl_elem_value_t *v;
	int rc = -1, raw = volume_raw(msg[1]);
	if (snd_ctl_open(&ctl, "hw:0", 0) < 0) return -1;
	snd_ctl_elem_value_alloca(&v);
	snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_value_set_name(v, VOLUME_CTL);
	snd_ctl_elem_value_set_integer(v, 0, raw);
	snd_ctl_elem_value_set_integer(v, 1, raw);
	if (snd_ctl_elem_write(ctl, v) >= 0) rc = 0;
	snd_ctl_close(ctl);
	if (rc) fprintf(stderr, "miot: cannot set '%s'\n", VOLUME_CTL);
	return rc;
}

static void save(const struct device *d)
{
	char tmp[300];
	snprintf(tmp, sizeof tmp, "%s.new", d->state_path);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "volume = %d\nmute = %d\nrate = %d\nmicmute = %d\nsleep = %d\nsleep_manual = %d\n"
		"day_volume = %d\nnight_volume = %d\n"
		"nm_total = %s\nnm_light = %s\nnm_volume = %s\nnm_start = %s\nnm_stop = %s\n",
		d->volume, d->mute, d->rate, d->micmute, d->sleep, d->sleep_manual,
		d->day_volume, d->night_volume, d->nm_total, d->nm_light, d->nm_volume, d->nm_start, d->nm_stop);
	if (fclose(f) == 0) rename(tmp, d->state_path);
	else remove(tmp);
}

struct device *device_new(const struct config *cfg)
{
	struct device *d = calloc(1, sizeof *d);
	if (!d) return NULL;
	snprintf(d->state_path, sizeof d->state_path, "%s", config_get(cfg, "miot.state_file", "/data/lx06/miot.state"));
	struct config *id = config_load(config_get(cfg, "aivs.identity", "/data/lx06/aivs.id"));
	snprintf(d->sn, sizeof d->sn, "%s", config_get(id, "sn", ""));
	config_free(id);
	struct config *st = config_load(d->state_path);
	d->volume = config_int(st, "volume", config_int(cfg, "miot.volume", 50));
	d->mute = config_int(st, "mute", 0);
	d->rate = config_int(st, "rate", 0);
	d->micmute = config_int(st, "micmute", 0);
	d->sleep = config_int(st, "sleep", config_int(st, "silent", 0));
	d->sleep_manual = config_int(st, "sleep_manual", 0);
	/* the stock defaults (/etc/init.d/led nightmode_config_init); old files only had legacy fields */
	const char *vtotal = config_get(st, "nm_total", "");
	if (*vtotal) {
		snprintf(d->nm_total, sizeof d->nm_total, "%s", vtotal);
		snprintf(d->nm_light, sizeof d->nm_light, "%s", config_get(st, "nm_light", "night"));
		snprintf(d->nm_volume, sizeof d->nm_volume, "%s", config_get(st, "nm_volume", "night"));
		snprintf(d->nm_start, sizeof d->nm_start, "%s", config_get(st, "nm_start", "22:00"));
		snprintf(d->nm_stop, sizeof d->nm_stop, "%s", config_get(st, "nm_stop", "06:00"));
	} else {
		snprintf(d->nm_total, sizeof d->nm_total, "%s", config_int(st, "nodisturb", 1) ? "night" : "normal");
		snprintf(d->nm_light, sizeof d->nm_light, "%s", "night");
		snprintf(d->nm_volume, sizeof d->nm_volume, "%s", "night");
		snprintf(d->nm_start, sizeof d->nm_start, "%s", "22:00");
		snprintf(d->nm_stop, sizeof d->nm_stop, "%s", "06:00");
	}
	const char *period = config_get(st, "period", "");
	if (period[0]) {
		char a[8] = "", b[8] = "";
		if (sscanf(period, "%7[^-]-%7s", a, b) == 2 && !parse_hhmm(a, &(int){0}) && !parse_hhmm(b, &(int){0})) {
			snprintf(d->nm_start, sizeof d->nm_start, "%.5s", a);
			snprintf(d->nm_stop, sizeof d->nm_stop, "%.5s", b);
		}
	}
	d->day_volume = config_int(st, "day_volume", d->volume);
	d->night_volume = config_int(st, "night_volume", d->volume);
	config_free(st);
	if (d->volume < 0 || d->volume > 100) d->volume = 50;
	if (d->day_volume < 0 || d->day_volume > 100) d->day_volume = d->volume;
	if (d->night_volume < 0 || d->night_volume > 100) d->night_volume = d->volume;
	d->eff_total = d->eff_light = d->eff_volume = d->in_window = -1;
	/* First tick always applies the scheduled volume. Avoid a second write at
	 * startup (and briefly restoring daytime gain during the night). */
	device_tick(d, time(NULL));
	return d;
}

void device_free(struct device *d) { free(d); }

int device_native(int siid, int piid)
{
	return (siid == 1 && piid == 5) || (siid == 2 && (piid == 1 || piid == 2)) || (siid == 7 && piid == 3) ||
	       (siid == 9 && (piid == 1 || piid == 2));
}

static int set_period(struct device *d, const char *s)
{
	if (!s || strlen(s) != 11 || s[2] != ':' || s[5] != '-' || s[8] != ':') return -1;
	char a[6], b[6];
	memcpy(a, s, 5);
	a[5] = 0;
	memcpy(b, s + 6, 5);
	b[5] = 0;
	if (parse_hhmm(a, &(int){0}) || parse_hhmm(b, &(int){0})) return -1;
	snprintf(d->nm_start, sizeof d->nm_start, "%s", a);
	snprintf(d->nm_stop, sizeof d->nm_stop, "%s", b);
	return 0;
}

int device_get(struct device *d, int siid, int piid, cJSON **value)
{
	if (siid == 1 && piid == 5) *value = cJSON_CreateString(d->sn);
	else if (siid == 2 && piid == 1) *value = cJSON_CreateNumber(d->volume);
	else if (siid == 2 && piid == 2) *value = cJSON_CreateBool(d->mute);
	else if (siid == 4 && piid == 1) *value = cJSON_CreateBool(d->micmute);
	else if (siid == 7 && piid == 3) *value = cJSON_CreateBool(d->sleep);
	else if (siid == 9 && piid == 1) *value = cJSON_CreateBool(!strcmp(d->nm_total, "night"));
	else if (siid == 9 && piid == 2) {
		char p[24];
		snprintf(p, sizeof p, "%s-%s", d->nm_start, d->nm_stop);
		*value = cJSON_CreateString(p);
	} else return -4003;
	return 0;
}

int device_set(struct device *d, int siid, int piid, const cJSON *v)
{
	if (siid == 2 && piid == 1) {
		if (!cJSON_IsNumber(v) || v->valuedouble != (int)v->valuedouble || v->valuedouble < 0 || v->valuedouble > 100)
			return -4005;
		d->volume = (int)v->valuedouble;
		if (d->volume > 0) d->mute = 0;
		if (d->eff_volume == 1) d->night_volume = d->volume;
		else d->day_volume = d->volume;
	} else if (siid == 2 && piid == 2) {
		if (!cJSON_IsBool(v)) return -4005;
		d->mute = cJSON_IsTrue(v);
	} else if (siid == 7 && piid == 3) {
		if (!cJSON_IsBool(v)) return -4005;
		d->sleep = cJSON_IsTrue(v);
		d->sleep_manual = 1;
	} else if (siid == 9 && piid == 1) {
		if (!cJSON_IsBool(v)) return -4005;
		snprintf(d->nm_total, sizeof d->nm_total, "%s", cJSON_IsTrue(v) ? "night" : "normal");
	} else if (siid == 9 && piid == 2) {
		if (!cJSON_IsString(v) || set_period(d, v->valuestring)) return -4005;
	} else {
		return -4003;
	}
	if (siid == 2) mixer_apply(d);
	save(d);
	return 0;
}

/* the stock "props" report after login (legacy names) */
cJSON *device_props(const struct device *d)
{
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "speaker_SpeakerVolume", d->volume);
	cJSON_AddNumberToObject(p, "speaker_SpeakerRate", d->rate);
	cJSON_AddBoolToObject(p, "speaker_SpeakerMute", d->mute);
	cJSON_AddBoolToObject(p, "microphone_MicrophoneMute", d->micmute);
	cJSON_AddBoolToObject(p, "IntelligentSpeaker_SleepMode", d->sleep);
	cJSON_AddBoolToObject(p, "NoDisturb_NoDisturbSwitch", !strcmp(d->nm_total, "night"));
	char period[24];
	snprintf(period, sizeof period, "%s-%s", d->nm_start, d->nm_stop);
	cJSON_AddStringToObject(p, "NoDisturb_EnableTimePeriod", period);
	cJSON_AddStringToObject(p, "IntelligentSpeaker_Audio_Id", "");
	return p;
}

/* ---- the legacy miIO interface the Mi Home plugin uses (miio_helper's method table at 0x3fa30) ----
 *   get_prop ["speaker_SpeakerVolume", ...] -> [30, ...] (8 names, case-insensitive; unknown -> "NULL")
 *   set_<name> [value] -> ["ok"]; booleans arrive as "true"/"false" (strings or JSON booleans)
 * Sleep mode and microphone mute are kept as state for the services that act on them. */

static cJSON *legacy_value(const struct device *d, const char *name)
{
	if (!strcasecmp(name, "speaker_SpeakerVolume")) return cJSON_CreateNumber(d->volume);
	if (!strcasecmp(name, "speaker_SpeakerRate")) return cJSON_CreateNumber(d->rate);
	if (!strcasecmp(name, "speaker_SpeakerMute")) return cJSON_CreateBool(d->mute);
	if (!strcasecmp(name, "microphone_MicrophoneMute")) return cJSON_CreateBool(d->micmute);
	if (!strcasecmp(name, "IntelligentSpeaker_SleepMode")) return cJSON_CreateBool(d->sleep);
	if (!strcasecmp(name, "NoDisturb_NoDisturbSwitch")) return cJSON_CreateBool(!strcmp(d->nm_total, "night"));
	if (!strcasecmp(name, "NoDisturb_EnableTimePeriod")) {
		char p[24];
		snprintf(p, sizeof p, "%s-%s", d->nm_start, d->nm_stop);
		return cJSON_CreateString(p);
	}
	if (!strcasecmp(name, "IntelligentSpeaker_Audio_Id")) return cJSON_CreateString("");
	return NULL;
}

cJSON *device_get_prop(const struct device *d, const cJSON *names)
{
	cJSON *r = cJSON_CreateArray();
	const cJSON *n;
	cJSON_ArrayForEach(n, names) {
		cJSON *v = cJSON_IsString(n) ? legacy_value(d, n->valuestring) : NULL;
		cJSON_AddItemToArray(r, v ? v : cJSON_CreateString("NULL"));
	}
	return r;
}

static int as_bool(const cJSON *v, int *out)
{
	if (cJSON_IsBool(v)) { *out = cJSON_IsTrue(v); return 0; }
	if (cJSON_IsString(v) && (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "false"))) {
		*out = v->valuestring[0] == 't';
		return 0;
	}
	if (cJSON_IsNumber(v)) { *out = v->valuedouble != 0; return 0; }
	return -1;
}

static int as_int(const cJSON *v, int *out)
{
	if (cJSON_IsNumber(v) && v->valuedouble == v->valueint) { *out = v->valueint; return 0; }
	if (cJSON_IsString(v) && *v->valuestring) {
		char *end;
		errno = 0;
		long n = strtol(v->valuestring, &end, 10);
		if (!errno && !*end && n >= INT_MIN && n <= INT_MAX) { *out = (int)n; return 0; }
	}
	return -1;
}

int device_set_legacy(struct device *d, const char *method, const cJSON *params, cJSON **changed)
{
	const cJSON *v = cJSON_GetArrayItem(params, 0);
	const char *name = NULL;
	int b, i, mixer = 0;
	if (!strcmp(method, "set_speaker_SpeakerVolume") || !strcmp(method, "set_speaker_up") ||
	    !strcmp(method, "set_speaker_down")) {
		if (!strcmp(method, "set_speaker_SpeakerVolume")) {
			if (as_int(v, &i) || i < 0 || i > 100) return -2;
		} else {
			i = d->volume + (method[12] == 'u' ? 10 : -10);
			i = i < 0 ? 0 : i > 100 ? 100 : i;
		}
		cJSON volume = { .type = cJSON_Number, .valuedouble = i, .valueint = i };
		if (device_set(d, 2, 1, &volume)) return -2;
		mixer = 1;
		name = "speaker_SpeakerVolume";
	} else if (!strcmp(method, "set_speaker_SpeakerMute")) {
		if (as_bool(v, &b)) return -2;
		cJSON mute = { .type = b ? cJSON_True : cJSON_False };
		if (device_set(d, 2, 2, &mute)) return -2;
		mixer = 1;
		name = "speaker_SpeakerMute";
	} else if (!strcmp(method, "set_speaker_SpeakerRate")) {
		if (as_int(v, &i)) return -2;
		d->rate = i;
		name = "speaker_SpeakerRate";
	} else if (!strcmp(method, "set_IntelligentSpeaker_SleepMode")) {
		if (as_bool(v, &b)) return -2;
		d->sleep = b;
		d->sleep_manual = 1;
		name = "IntelligentSpeaker_SleepMode";
	} else if (!strcmp(method, "set_NoDisturb_NoDisturbSwitch")) {
		if (as_bool(v, &b)) return -2;
		snprintf(d->nm_total, sizeof d->nm_total, "%s", b ? "night" : "normal");
		name = "NoDisturb_NoDisturbSwitch";
	} else if (!strcmp(method, "set_NoDisturb_EnableTimePeriod")) {
		if (!cJSON_IsString(v) || set_period(d, v->valuestring)) return -2;
		name = "NoDisturb_EnableTimePeriod";
	} else {
		return -1;
	}
	if (!mixer) save(d); /* device_set already applied and saved mixer changes */
	if (changed) {
		*changed = cJSON_CreateObject();
		cJSON_AddItemToObject(*changed, name, legacy_value(d, name));
		if (mixer && strcmp(name, "speaker_SpeakerMute"))	/* volume changes can clear mute */
			cJSON_AddItemToObject(*changed, "speaker_SpeakerMute", legacy_value(d, "speaker_SpeakerMute"));
	}
	return 0;
}

/* ---- what the apps set over the mina channel (the stock ubus objects mediaplayer and nightmode) ---- */

int device_volume(const struct device *d) { return d->volume; }

int device_sleep(const struct device *d) { return d->sleep; }

cJSON *device_nightmode(const struct device *d)
{
	cJSON *j = cJSON_CreateObject();
	cJSON_AddStringToObject(j, "sleep_mode", d->sleep ? "night" : "normal");
	cJSON_AddStringToObject(j, "total", d->nm_total);
	cJSON_AddStringToObject(j, "light", d->nm_light);
	cJSON_AddStringToObject(j, "volume", d->nm_volume);
	cJSON_AddStringToObject(j, "start", d->nm_start);
	cJSON_AddStringToObject(j, "stop", d->nm_stop);
	return j;
}

cJSON *device_nightmode_full(const struct device *d)
{
	cJSON *j = device_nightmode(d);
	cJSON_AddStringToObject(j, "current_total", d->eff_total == 1 ? "night" : "normal");
	cJSON_AddStringToObject(j, "current_light", d->eff_light == 1 ? "night" : "normal");
	cJSON_AddStringToObject(j, "current_volume", d->eff_volume == 1 ? "night" : "normal");
	cJSON_AddNumberToObject(j, "volume_now", d->volume);
	return j;
}

int device_micmute(const struct device *d) { return d->micmute; }

void device_micmute_cache(struct device *d, int muted)
{
	d->micmute = muted != 0;
	save(d);
}

static int is_mode(const char *s) { return s && (!strcmp(s, "night") || !strcmp(s, "normal")); }

static int is_hhmm(const char *s)
{
	return s && strlen(s) == 5 && s[2] == ':' && s[0] >= '0' && s[0] <= '2' && s[1] >= '0' && s[1] <= '9' &&
	       s[3] >= '0' && s[3] <= '5' && s[4] >= '0' && s[4] <= '9' && (s[0] - '0') * 10 + s[1] - '0' < 24;
}

int device_sleep_mode(struct device *d, const char *value)
{
	if (!is_mode(value)) return -1;
	d->sleep = !strcmp(value, "night");
	d->sleep_manual = 1;
	save(d);
	return 0;
}

int device_nightmode_set(struct device *d, const cJSON *msg)
{
	static const char *const keys[] = { "total", "light", "volume", "start", "stop" };
	char *dst[] = { d->nm_total, d->nm_light, d->nm_volume, d->nm_start, d->nm_stop };
	for (int i = 0; i < 5; i++) {	/* validate all first */
		const cJSON *v = cJSON_GetObjectItem(msg, keys[i]);
		if (v && !(i < 3 ? is_mode(cJSON_GetStringValue(v)) : is_hhmm(cJSON_GetStringValue(v)))) return -1;
	}
	for (int i = 0; i < 5; i++) {
		const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(msg, keys[i]));
		if (v) snprintf(dst[i], 8, "%s", v);
	}
	save(d);
	return 0;
}
