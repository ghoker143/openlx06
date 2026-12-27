/*
 * lx06-alarm: alarms and timers (the stock alarmd role).
 *
 *   lx06-alarm [-f /data/lx06/alarms.json] [-r /data/lx06/sound] [-w workday.json] [-s socket] [-S sound socket]
 *              [-b miot bus socket] [-c assistant.conf] [-v]
 *
 * Sources of alarms
 *   - the speech cloud: lx06-assistant forwards every Alerts.* directive here, e.g. "明天早上七点叫我起床" ->
 *     Alerts.SetAlert {"id":"<uuid>","type":"ALARM","datetime":"2026-12-20T07:00:00+08:00","circle":"ONCE",
 *     "event":"起床","reminder":"该起床啦","ringtone":{...},"time_reminder":"...", ...}
 *   - local clients (agent, scripts): the same socket, see below.
 * Alarms are kept in -f (survive reboots) and fire from the local clock (TZ CST-8), with or without network.
 *
 * Ringing: resource.c supplies speech and cloud music, with local fallback (stock alarmDefault.opus /
 * timer_default.opus from -r, or a generated beep). All play as class "alarm" through lx06-sound until stopped or
 * for 9-11 minutes (stock). Stops: any key (the key device is grabbed while ringing, so a key only stops the alarm), the
 * wake word (audiod "wakeup" event: the user wants to talk), Alerts.StopAlert, MIoT action 6.1 (alarm_stop),
 * or {"op":"stop"}.
 *
 * The cloud keeps a copy of the lists (report.c, stock alm_report_mibrain): sent at start and after every change,
 * so "我有几个闹钟" and "删掉明天的闹钟" work from the speech cloud. alarm.report = 0 in assistant.conf turns it off.
 *
 * Socket /run/lx06/alarm.sock (SOCK_SEQPACKET, one JSON request per packet, one JSON reply; peers: root, lx06-agent
 * or the user we run as):
 *   {"op":"directive","name":"SetAlert","payload":{...}}  an Alerts.* directive (from lx06-assistant)
 *   {"op":"set","alert":{...}}                           create or replace (same fields as SetAlert)
 *   {"op":"timer","seconds":600,"event":"泡面"}            countdown timer
 *   {"op":"get_volume"}  {"op":"set_volume","volume":30}  default alarm volume, independent of media
 *   {"op":"delete","id":"..."}  {"op":"list"}  {"op":"stop"}
 * Reply {"ok":true,...} or {"ok":false,"error":"..."}; list -> {"ok":true,"alarms":[...],"ringing":"<id>"}.
 *
 * The App (Mi Home speaker page) manages alarms through the stock alarmd ubus object "alarm", which reaches us over
 * the mina channel as lx06-miot requests "ubus.alarm.<method>" (we register ubus.alarm.*). Replies are
 * {"code":N[,"info":"<JSON text>"]} like the stock object; codes: 1 parameter missing, 1002 no timers,
 * 1004 no such id, 1005 unknown type.
 *   alarm_query  {type:"alarm"|"timer"} -> info {"alarm":[{id,timestamp,circle,status,volume,event[,extra,
 *                ringtone_query,ringtone_type,display_txt]}]} / {"timer":[{id,timestamp,volume,event}]}
 *   alarm_create {type,timestamp,circle,status,volume,event,extra,behavior,ringtone_query,ringtone_type,display_txt,
 *                time_reminder} -> info {"baby_course":{"id":..}} (sic, stock)
 *   alarm_modify {type,id,+create fields}  alarm_delete / alarm_close / alarm_open {type,id}
 *   (also without the alarm_ prefix). timestamp: epoch seconds; circle: 0 ONCE, 1 EVERYDAY, 2 WORKDAY,
 *   3 MONDAY_TO_FRIDAY, 4 HOLIDAY, 5 WEEKEND, 6 WEEKLY, 7 MONTHLY, 8 YEARLY; status: 0 open, 1 closed.
 */
#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "backend.h"
#include "oggopus.h"
#include "report.h"
#include "resource.h"

/* ring length as stock mediaplayer: 540 + rand() % 120 s (9-11 minutes) */
#define RING_SECONDS() (540 + rand() % 120)
#define MAXCLI 8
#define LOOKAHEAD_DAYS 400

static int verbose;
#define LOG(...) do { fprintf(stderr, "alarm: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define DBG(...) do { if (verbose) LOG(__VA_ARGS__); } while (0)

static const char *store_path = "/data/lx06/alarms.json";
static const char *sound_dir = "/data/lx06/sound";
static const char *workday_path = "/data/lx06/workday.json";
static const char *sound_sock = "/run/lx06/sound.sock";
static const char *bus_path = "/run/lx06/miot.sock";
static const char *assistant_conf;
static cJSON *alarms;		/* array of alert objects (the cloud's fields + "status") */
static int report_dirty = 1;	/* the cloud has not seen the current list (see report.c) */
static int alarm_volume = 30; /* stock player.cfg: alarm 30, timer 59, minimum 6 */

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---------- time rules ---------- */

/* "2026-12-20T07:00:00+08:00" (offset optional, then local time) -> epoch */
static int parse_datetime(const char *s, time_t *out)
{
	struct tm tm = { 0 };
	int oh = 0, om = 0, n = 0;
	char sign = 0;
	if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
			 &tm.tm_sec, &n) < 6)
		return -1;
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	if (s[n] == '+' || s[n] == '-') {
		sign = s[n];
		if (sscanf(s + n + 1, "%d:%d", &oh, &om) < 1) return -1;
		time_t t = timegm(&tm) - (sign == '+' ? 1 : -1) * (oh * 3600 + om * 60);
		*out = t;
	} else {
		tm.tm_isdst = -1;
		*out = mktime(&tm);
	}
	return *out == (time_t)-1 ? -1 : 0;
}

/* optional /data/lx06/workday.json {"holiday":["2026-10-01",...],"workday":["2026-10-11",...]}: statutory
 * holidays and make-up working days; without it WORKDAY/HOLIDAY fall back to Monday-Friday / weekend. */
static int calendar_override(const struct tm *d)
{
	static cJSON *cal;
	static time_t loaded;
	struct stat st;
	if (!stat(workday_path, &st) && st.st_mtime != loaded) {
		cJSON_Delete(cal);
		cal = NULL;
		FILE *f = fopen(workday_path, "r");
		if (f) {
			static char buf[65536];
			size_t n = fread(buf, 1, sizeof buf - 1, f);
			buf[n] = 0;
			fclose(f);
			cal = cJSON_Parse(buf);
		}
		loaded = st.st_mtime;
	}
	if (!cal) return 0;
	char day[40];
	snprintf(day, sizeof day, "%04d-%02d-%02d", d->tm_year + 1900, d->tm_mon + 1, d->tm_mday);
	cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(cal, "holiday"))
		if (cJSON_IsString(x) && !strcmp(x->valuestring, day)) return -1;
	cJSON_ArrayForEach(x, cJSON_GetObjectItem(cal, "workday"))
		if (cJSON_IsString(x) && !strcmp(x->valuestring, day)) return 1;
	return 0;
}

static int is_workday(const struct tm *d)
{
	int o = calendar_override(d);
	if (o) return o > 0;
	return d->tm_wday >= 1 && d->tm_wday <= 5;
}

/* WEEKLY: days from circle_extra, else the weekday of datetime. The App sends day names ("tue sat", captured
 * 2026-12-19); digits 1-7 (Monday..Sunday) are accepted too; any separators. */
static int weekly_match(cJSON *a, const struct tm *d, const struct tm *first)
{
	static const char *const names[] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };
	const char *ex = cJSON_GetStringValue(cJSON_GetObjectItem(a, "circle_extra"));
	int any = 0;
	for (const char *p = ex; p && *p;) {
		if (*p >= '1' && *p <= '7') {
			any = 1;
			if ((*p - '0') % 7 == d->tm_wday) return 1;
			p++;
			continue;
		}
		int k = -1;
		for (int i = 0; i < 7; i++)
			if (!strncasecmp(p, names[i], 3)) k = i;
		if (k >= 0) {
			any = 1;
			if (k == d->tm_wday) return 1;
			while (*p && *p != ' ' && *p != ',' && *p != ';') p++;	/* "tue" or "tuesday" */
		} else {
			p++;
		}
	}
	return !any && d->tm_wday == first->tm_wday;
}

/* next firing time strictly after `after`, 0 if none */
static time_t next_fire(cJSON *a, time_t after)
{
	const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(a, "status"));
	if (status && strcmp(status, "OPEN")) return 0;
	time_t first;
	if (parse_datetime(cJSON_GetStringValue(cJSON_GetObjectItem(a, "datetime")), &first)) return 0;
	const char *circle = cJSON_GetStringValue(cJSON_GetObjectItem(a, "circle"));
	if (!circle || !strcmp(circle, "ONCE")) return first > after ? first : 0;
	struct tm f;
	localtime_r(&first, &f);
	time_t day0 = after > first ? after : first - 1;
	struct tm d;
	localtime_r(&day0, &d);
	d.tm_hour = f.tm_hour;
	d.tm_min = f.tm_min;
	d.tm_sec = f.tm_sec;
	for (int i = 0; i < LOOKAHEAD_DAYS; i++, d.tm_mday++) {
		struct tm c = d;
		c.tm_isdst = -1;
		time_t t = mktime(&c);	/* normalises the day */
		if (t <= after || t < first) continue;
		int ok;
		if (!strcmp(circle, "EVERYDAY")) ok = 1;
		else if (!strcmp(circle, "MONDAY_TO_FRIDAY")) ok = c.tm_wday >= 1 && c.tm_wday <= 5;
		else if (!strcmp(circle, "WORKDAY")) ok = is_workday(&c);
		else if (!strcmp(circle, "WEEKEND")) ok = c.tm_wday == 0 || c.tm_wday == 6;
		else if (!strcmp(circle, "HOLIDAY")) ok = !is_workday(&c);
		else if (!strcmp(circle, "WEEKLY")) ok = weekly_match(a, &c, &f);
		else if (!strcmp(circle, "MONTHLY")) ok = c.tm_mday == f.tm_mday;
		else if (!strcmp(circle, "YEARLY")) ok = c.tm_mday == f.tm_mday && c.tm_mon == f.tm_mon;
		else { LOG("unknown circle %s, treated as ONCE", circle); return first > after ? first : 0; }
		if (ok) return t;
	}
	return 0;
}

/* ---------- store ---------- */

/* Keep the alarm list compatible with the original array-only format. */
static int save_volume(int pct)
{
	char path[512], tmp[520];
	if (snprintf(path, sizeof path, "%s.volume", store_path) >= (int)sizeof path) return -1;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) return -1;
	int ok = fprintf(f, "%d\n", pct) > 0 && !fflush(f) && !fsync(fileno(f));
	if (fclose(f) || !ok || rename(tmp, path)) { unlink(tmp); return -1; }
	alarm_volume = pct;
	return 0;
}

static int save(void)
{
	char tmp[256];
	snprintf(tmp, sizeof tmp, "%s.tmp", store_path);
	char *s = cJSON_Print(alarms);
	FILE *f = s ? fopen(tmp, "w") : NULL;
	report_dirty = 1;
	int rc = -1;
	if (f) {
		fputs(s, f);
		if (fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0 && rename(tmp, store_path) == 0) rc = 0;
		else {
			LOG("cannot write %s", tmp);
			unlink(tmp);
		}
	}
	free(s);
	return rc;
}

static void load(void)
{
	char path[512];
	snprintf(path, sizeof path, "%s.volume", store_path);
	FILE *f = fopen(path, "r");
	if (f) {
		int pct;
		if (fscanf(f, "%d", &pct) == 1 && pct >= 6 && pct <= 100) alarm_volume = pct;
		fclose(f);
	}
	f = fopen(store_path, "r");
	if (f) {
		fseek(f, 0, SEEK_END);
		long n = ftell(f);
		rewind(f);
		char *b = n > 0 && n < (1 << 20) ? malloc((size_t)n + 1) : NULL;
		if (b && fread(b, 1, (size_t)n, f) == (size_t)n) { b[n] = 0; alarms = cJSON_Parse(b); }
		free(b);
		fclose(f);
	}
	if (!cJSON_IsArray(alarms)) { cJSON_Delete(alarms); alarms = cJSON_CreateArray(); }
}

static void new_id(char out[37]);

static int find(const char *id)
{
	int i = 0;
	cJSON *x;
	cJSON_ArrayForEach(x, alarms) {
		const char *xid = cJSON_GetStringValue(cJSON_GetObjectItem(x, "id"));
		if (xid && id && !strcmp(xid, id)) return i;
		i++;
	}
	return -1;
}

static const char *upsert(cJSON *a)
{
	cJSON *v = cJSON_GetObjectItem(a, "volume");
	if (v && (!cJSON_IsNumber(v) || v->valuedouble != v->valueint || v->valueint < 0 || v->valueint > 100))
		return "volume out of range";
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
	time_t t;
	if (!id || parse_datetime(cJSON_GetStringValue(cJSON_GetObjectItem(a, "datetime")), &t)) return "id and datetime required";
	cJSON *c = cJSON_Duplicate(a, 1);
	if (!c) return "out of memory";
	if (!cJSON_GetObjectItem(c, "status")) cJSON_AddStringToObject(c, "status", "OPEN");
	int i = find(id);
	cJSON *old = NULL;
	if (i >= 0) {
		old = cJSON_DetachItemFromArray(alarms, i);
		cJSON_InsertItemInArray(alarms, i, c);
	} else {
		cJSON_AddItemToArray(alarms, c);
	}
	if (save()) {
		if (i >= 0) {
			cJSON_DetachItemFromArray(alarms, i);
			cJSON_InsertItemInArray(alarms, i, old);
		} else {
			cJSON_DeleteItemFromArray(alarms, cJSON_GetArraySize(alarms) - 1);
		}
		return "cannot persist";
	}
	cJSON_Delete(old);
	time_t nx = next_fire(c, time(NULL));
	char buf[32] = "never";
	if (nx) strftime(buf, sizeof buf, "%F %T", localtime(&nx));
	LOG("set %s %s %s next %s", cJSON_GetStringValue(cJSON_GetObjectItem(c, "type")) ?: "ALARM",
	    cJSON_GetStringValue(cJSON_GetObjectItem(c, "circle")) ?: "ONCE", id, buf);
	return NULL;
}

static int del(const char *id)
{
	int i = find(id);
	if (i < 0) return -1;
	cJSON *removed = cJSON_DetachItemFromArray(alarms, i);
	if (save()) {
		cJSON_InsertItemInArray(alarms, i, removed);
		return -2;
	}
	cJSON_Delete(removed);
	LOG("deleted %s", id);
	return 0;
}

/* ---------- ringtone ---------- */

/* The stock ringtones, up to a minute long: decoded while they play, loaded only for that time. Without the file:
 * beeps. */
static struct {
	struct oggopus file;
	int open;
	int16_t pcm[OGGOPUS_FRAMES * 2];
	int frames, pos;	/* decoded, and played of them */
	int beat;
} tone;

static void tone_close(void)
{
	if (tone.open) oggopus_close(&tone.file);
	tone.open = tone.frames = tone.pos = tone.beat = 0;
}

static void tone_open(int timer)
{
	static const char *const name[] = { "timer_default.opus", "alarmDefault.opus" };
	tone_close();
	for (int i = !timer; i < 2 && !tone.open; i++) {
		char p[256];
		snprintf(p, sizeof p, "%s/%s", sound_dir, name[i]);
		tone.open = !oggopus_open_file(&tone.file, p);
		if (!tone.open) LOG("%s missing", p);
	}
}

/* 100 ms: four beeps of 880 Hz a quarter of a second apart, then silence for a second */
static void beep(void)
{
	tone.frames = 4800;
	for (int i = 0; i < tone.frames; i++) {
		int t = tone.beat * tone.frames + i, u = t % 12000;
		tone.pcm[i] = t < 48000 && u < 4800 ?
			(int16_t)(9000 * sin(M_PI * u / 4800) * sin(2 * M_PI * 880 * u / 48000.0)) : 0;
	}
	tone.beat = (tone.beat + 1) % 20;
}

/* the next PCM, at most 100 ms; returns the number of frames */
static int tone_read(const int16_t **pcm, int *channels)
{
	if (tone.pos == tone.frames) {
		tone.pos = tone.frames = 0;
		for (int i = 0; tone.open && !tone.frames && i < 2; i++)	/* from the start again at the end */
			if (!(tone.frames = oggopus_read(&tone.file, tone.pcm))) oggopus_rewind(&tone.file);
		if (!tone.frames) {
			if (tone.open) tone_close();
			beep();
		}
	}
	int n = tone.frames - tone.pos < 4800 ? tone.frames - tone.pos : 4800;
	*channels = tone.open ? tone.file.channels : 1;
	*pcm = tone.pcm + tone.pos * *channels;
	tone.pos += n;
	return n;
}

/* ---------- ringing ---------- */

#define MAX_RING_ITEMS 64
struct ring_item {
	char id[37];
	int kind;
	int present;
	char event[64];
	char reminder[128];
};

static struct {
	int fd;			/* lx06-sound connection, -1 when not ringing */
	char id[96];
	struct ring_item items[MAX_RING_ITEMS];
	int item_count;
	cJSON *queued[MAX_RING_ITEMS];
	int queued_count;
	long long group_started_ms;
	int volume, follows_default;
	long long until;
	int keys;		/* grabbed key device */
	pid_t worker;
	int resource, channels;
	uint32_t rate;
	long long last_pcm;
	struct audio_packet packet;
	size_t pending;
} ring = { .fd = -1, .keys = -1, .resource = -1 };

static void start_resources(const cJSON *a)
{
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return;
	pid_t parent = getpid();
	pid_t child = fork();
	if (!child) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent || dup2(pair[1], 3) < 0) _exit(1);
		/* Do not retain the sound socket, grabbed keys, bus or clients. */
		if (syscall(SYS_close_range, 4u, ~0u, 0))
			for (int fd = 4; fd < 1024; fd++) close(fd);
		play_resources(3, assistant_conf, a);
		for (int i = 0; i < MAX_RING_ITEMS; i++)
			if (ring.items[i].present && strcmp(ring.items[i].id, ring.id))
				play_reminder(3, assistant_conf, ring.items[i].event);
		_exit(0);
	}
	close(pair[1]);
	if (child < 0) { close(pair[0]); return; }
	ring.worker = child;
	ring.resource = pair[0];
}

static void stop_resources(void)
{
	if (ring.resource >= 0) close(ring.resource);
	ring.resource = -1;
	if (ring.worker > 0) {
		kill(ring.worker, SIGKILL);
		while (waitpid(ring.worker, NULL, 0) < 0 && errno == EINTR) {}
		ring.worker = 0;
	}
	ring.pending = ring.last_pcm = 0;
}

static int open_keys(void)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int fd = -1;
	while (d && (e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5)) continue;
		char p[300], name[64] = "";
		snprintf(p, sizeof p, "/dev/input/%s", e->d_name);
		int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (f < 0) continue;
		if (ioctl(f, EVIOCGNAME(sizeof name), name) >= 0 && !strcmp(name, "adc-keys")) { fd = f; break; }
		close(f);
	}
	if (d) closedir(d);
	return fd;
}

static void ring_item_refresh(void)
{
	ring.item_count = 0;
	ring.id[0] = 0;
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		if (!ring.items[i].present) continue;
		if (!ring.item_count) {
			snprintf(ring.id, sizeof ring.id, "%s", ring.items[i].id);
		}
		ring.item_count++;
	}
}

static void start_ring(cJSON *a);
static void stop_ring(const char *why);
static int add_ring_item(const cJSON *a);
static void queue_due_alarm(cJSON *snap, time_t due);

static long long queued_due(const cJSON *a)
{
	const cJSON *v = cJSON_GetObjectItem(a, "_due_timestamp");
	return cJSON_IsNumber(v) ? (long long)v->valuedouble : 0;
}

static void start_next_pending(const char *why)
{
	cJSON *next = NULL;
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		cJSON *candidate = ring.queued[i];
		if (!candidate) continue;
		if (!next || queued_due(candidate) < queued_due(next) ||
		    (queued_due(candidate) == queued_due(next) && strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(candidate, "id")) ?: "", cJSON_GetStringValue(cJSON_GetObjectItem(next, "id")) ?: "") < 0))
			next = candidate;
	}
	if (!next) return;
	long long due = queued_due(next);
	stop_ring(why);
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		cJSON *item = ring.queued[i];
		if (!item || queued_due(item) != due) continue;
		ring.queued[i] = NULL;
		ring.queued_count--;
		if (ring.fd < 0) start_ring(item);
		else if (add_ring_item(item) < 0) LOG("ring group full");
		cJSON_Delete(item);
	}
	if (ring.fd >= 0 && ring.item_count > 1) {
		/* Restart once so the worker speaks every reminder in this merged group. */
		stop_resources();
		cJSON *primary = cJSON_GetArrayItem(alarms, find(ring.id));
		if (primary) start_resources(primary);
	}
}

static void ring_event(int slot, int ringing);

static void stop_ring(const char *why)
{
	if (ring.fd < 0) return;
	LOG("stop %s (%s)", ring.id, why);
	for (int i = 0; i < MAX_RING_ITEMS; i++)
		if (ring.items[i].present) {
			ring_event(i, 0);
		}
	close(ring.fd);		/* hanging up drops what lx06-sound still holds */
	ring.fd = -1;
	stop_resources();
	tone_close();
	if (ring.keys >= 0) { ioctl(ring.keys, EVIOCGRAB, 0); close(ring.keys); ring.keys = -1; }
	ring.id[0] = 0;
	ring.item_count = 0;
	for (int i = 0; i < MAX_RING_ITEMS; i++) ring.items[i].present = 0;
}

static void queue_due_alarm(cJSON *snap, time_t due)
{
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(snap, "id")) ?: "";
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		if (ring.items[i].present && !strcmp(ring.items[i].id, id)) goto duplicate;
		if (ring.queued[i] && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(ring.queued[i], "id")) ?: "", id)) goto duplicate;
	}
	for (int i = 0; i < MAX_RING_ITEMS; i++) if (!ring.queued[i]) {
		cJSON_AddNumberToObject(snap, "_due_timestamp", (double)due);
		ring.queued[i] = snap;
		ring.queued_count++;
		return;
	}
	LOG("pending ring queue full: %s", id);
	cJSON_Delete(snap);
	return;
duplicate:
	cJSON_Delete(snap);
}

/* Disable/delete/snooze one logical instance while other simultaneous entries keep ringing. */
static int remove_ring_item(const char *id)
{
	if (!id) return 0;
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		if (!ring.queued[i] || strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(ring.queued[i], "id")) ?: "", id)) continue;
		cJSON_Delete(ring.queued[i]);
		ring.queued[i] = NULL;
		ring.queued_count--;
		return 1;
	}
	if (ring.fd < 0) return 0;
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		if (!ring.items[i].present || strcmp(ring.items[i].id, id)) continue;
		if (ring.item_count == 1) {
			stop_ring("item removed");
			return 1;
		}
		ring_event(i, 0);
		ring.items[i].present = 0;
		int was_primary = !strcmp(ring.id, id);
		if (was_primary) stop_resources();
		ring_item_refresh();
		if (was_primary) {
			/* Keep one sound socket and reset the resource worker for the new primary. */
			uint8_t reset = 'V';
			send(ring.fd, &reset, 1, MSG_NOSIGNAL);
			for (int j = 0; j < MAX_RING_ITEMS; j++) if (ring.items[j].present) {
				cJSON *primary = cJSON_GetArrayItem(alarms, find(ring.items[j].id));
				if (primary) start_resources(primary);
				break;
			}
		}
		return 1;
	}
	return 0;
}

static int send_volume(int fd, int pct)
{
	char h[96];
	int n = snprintf(h, sizeof h, "H{\"class\":\"alarm\",\"name\":\"alarm\",\"volume\":%d}", pct);
	return send(fd, h, n, MSG_NOSIGNAL) == n ? 0 : -1;
}

static int set_volume(cJSON *p)
{
	cJSON *v = cJSON_GetObjectItem(p, "volume");
	if (!cJSON_IsNumber(v) || v->valuedouble != v->valueint || v->valueint < 0 || v->valueint > 100) return -1;
	int pct = v->valueint < 6 ? 6 : v->valueint;
	return save_volume(pct);
}

static int add_ring_item(const cJSON *a)
{
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(a, "type"));
	for (int i = 0; i < MAX_RING_ITEMS; i++) {
		if (ring.items[i].present) continue;
		snprintf(ring.items[i].id, sizeof ring.items[i].id, "%.36s", cJSON_GetStringValue(cJSON_GetObjectItem(a, "id")) ?: "?");
		ring.items[i].present = 1;
		ring.items[i].kind = type && !strcmp(type, "TIMER") ? 2 : type && !strcmp(type, "REMINDER") ? 3 : 1;
		snprintf(ring.items[i].event, sizeof ring.items[i].event, "%s", cJSON_GetStringValue(cJSON_GetObjectItem(a, "event")) ?: "");
		snprintf(ring.items[i].reminder, sizeof ring.items[i].reminder, "%s", cJSON_GetStringValue(cJSON_GetObjectItem(a, "reminder")) ?: "");
		ring_item_refresh();
		ring_event(i, 1);
		return i;
	}
	return -1;
}

static void start_ring(cJSON *a)
{
	stop_ring("next alarm");
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sound_sock);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
		LOG("cannot reach lx06-sound: %s", strerror(errno));
		if (fd >= 0) close(fd);
		return;
	}
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(a, "type"));
	cJSON *v = cJSON_GetObjectItem(a, "volume");
	int timer = type && !strcmp(type, "TIMER");
	int pct = cJSON_IsNumber(v) && v->valueint > 0 && v->valueint <= 100 ? v->valueint : 0;
	ring.follows_default = !timer && !pct;
	ring.volume = pct ? (pct < 6 ? 6 : pct) : timer ? 59 : alarm_volume;
	if (send_volume(fd, ring.volume)) { close(fd); return; }
	ring.fd = fd;
	ring.rate = 0;
	tone_open(timer);
	ring.group_started_ms = now_ms();
	ring.until = ring.group_started_ms + RING_SECONDS() * 1000LL;
	ring.item_count = 0;
	if (add_ring_item(a) < 0) { close(fd); ring.fd = -1; return; }
	ring.keys = open_keys();
	if (ring.keys >= 0 && ioctl(ring.keys, EVIOCGRAB, 1)) DBG("cannot grab keys");
	start_resources(a);
	LOG("ringing %s (%s)", ring.id, ring.items[0].event);
}

/* Never wait on the network. Fill gaps with the stock loop, allowing a short
 * scheduling gap between adjacent decoded packets. */
static int next_packet(void)
{
	struct audio_packet *p = &ring.packet;
	if (ring.resource >= 0) {
		ssize_t n = recv(ring.resource, p, sizeof *p, MSG_DONTWAIT);
		if (n > (ssize_t)offsetof(struct audio_packet, data)) {
			ring.pending = n - offsetof(struct audio_packet, data);
			ring.last_pcm = now_ms();
			return 1;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
			if (ring.last_pcm && now_ms() - ring.last_pcm < 100) return 0;
		} else stop_resources();
	}
	ring.last_pcm = 0;
	const int16_t *pcm;
	int channels;
	size_t size = (size_t)tone_read(&pcm, &channels) * 2 * (size_t)channels;
	p->rate = 48000;
	p->channels = channels;
	p->data[0] = 'P';
	memcpy(p->data + 1, pcm, size);
	ring.pending = 1 + size;
	return 1;
}

/* Keep a packet across EAGAIN, including when its format was already sent. */
static void feed_ring(void)
{
	struct audio_packet *p = &ring.packet;
	for (int k = 0; k < 8 && ring.fd >= 0; k++) {
		if (ring.follows_default && ring.volume != alarm_volume) {
			if (send_volume(ring.fd, alarm_volume)) goto err;
			ring.volume = alarm_volume;
		}
		if (!ring.pending && !next_packet()) return;
		if (p->rate != ring.rate || p->channels != ring.channels) {
			uint8_t f[6] = { 'F' };
			memcpy(f + 1, &p->rate, 4);
			f[5] = p->channels;
			if (send(ring.fd, f, sizeof f, MSG_NOSIGNAL) < 0) goto err;
			ring.rate = p->rate;
			ring.channels = p->channels;
			DBG("%s %u Hz x%d", ring.last_pcm ? "resource" : "local", ring.rate, ring.channels);
		}
		if (send(ring.fd, p->data, ring.pending, MSG_NOSIGNAL) < 0) goto err;
		ring.pending = 0;
	}
	return;
err:
	if (errno != EAGAIN && errno != EINTR) stop_ring("lx06-sound gone");
}

/* ---------- requests ---------- */

static cJSON *reply_ok(void)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddBoolToObject(r, "ok", 1);
	return r;
}

static cJSON *reply_err(const char *e)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddBoolToObject(r, "ok", 0);
	cJSON_AddStringToObject(r, "error", e);
	return r;
}

/* every "id" string anywhere in a directive payload (the delete payloads are not captured yet) */
static int delete_ids(cJSON *x)
{
	int n = 0;
	if (!x) return 0;
	if (cJSON_IsObject(x)) {
		const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(x, "id"));
		if (id && !del(id)) n++;
	}
	cJSON *c;
	cJSON_ArrayForEach(c, x) n += delete_ids(c);
	return n;
}

static cJSON *directive(const char *name, cJSON *p)
{
	if (!name) return reply_err("no name");
	if (!strcmp(name, "SetVolume")) return set_volume(p) ? reply_err("cannot set volume") : reply_ok();
	if (!strcmp(name, "AdjustVolume")) {
		double delta = cJSON_GetNumberValue(cJSON_GetObjectItem(p, "volume"));
		if (!(delta >= -100 && delta <= 100) || delta != (int)delta) return reply_err("bad adjustment");
		int pct = alarm_volume + (int)delta;
		return save_volume(pct < 6 ? 6 : pct > 100 ? 100 : pct) ? reply_err("cannot set volume") : reply_ok();
	}
	if (!strcmp(name, "SetAlert")) {
		const char *e = upsert(p);
		return e ? reply_err(e) : reply_ok();
	}
	if (!strcmp(name, "StopAlert")) { stop_ring("StopAlert"); return reply_ok(); }
	if (!strcmp(name, "DeleteAlert") || !strcmp(name, "DeleteAlerts")) {
		char *s = cJSON_PrintUnformatted(p);
		LOG("%s %s", name, s ? s : "");
		free(s);
		int n = delete_ids(p);
		return n ? reply_ok() : reply_err("no matching alarm");
	}
	char *s = cJSON_PrintUnformatted(p);
	LOG("Alerts.%s not handled: %s", name, s ? s : "");
	free(s);
	return reply_err("not handled");
}

static int client_allowed(int fd)
{
	struct ucred cr;
	socklen_t l = sizeof cr;
	if (!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) && (!cr.uid || cr.uid == AGENT_UID || cr.uid == geteuid())) return 1;
	LOG("refused a client");
	return 0;
}

static cJSON *request(cJSON *q)
{
	const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(q, "op"));
	if (!op) return reply_err("no op");
	if (!strcmp(op, "get_volume") || !strcmp(op, "set_volume")) {
		if (!strcmp(op, "set_volume") && set_volume(q)) return reply_err("cannot set volume");
		cJSON *r = reply_ok();
		cJSON_AddNumberToObject(r, "volume", alarm_volume);
		return r;
	}
	if (!strcmp(op, "directive"))
		return directive(cJSON_GetStringValue(cJSON_GetObjectItem(q, "name")), cJSON_GetObjectItem(q, "payload"));
	if (!strcmp(op, "set")) {
		const char *e = upsert(cJSON_GetObjectItem(q, "alert"));
		return e ? reply_err(e) : reply_ok();
	}
	if (!strcmp(op, "timer")) {
		double sec = cJSON_GetNumberValue(cJSON_GetObjectItem(q, "seconds"));
		if (!(sec >= 1 && sec <= 86400 * 7)) return reply_err("seconds out of range");
		time_t t = time(NULL) + (time_t)sec;
		char dt[40], id[37];
		strftime(dt, sizeof dt, "%Y-%m-%dT%H:%M:%S", localtime(&t));
		new_id(id);
		cJSON *a = cJSON_CreateObject();
		cJSON_AddStringToObject(a, "id", id);
		cJSON_AddStringToObject(a, "type", "TIMER");
		cJSON_AddStringToObject(a, "datetime", dt);
		cJSON_AddStringToObject(a, "circle", "ONCE");
		const char *fields[] = { "event", "reminder", "time_reminder", "volume", NULL };
		for (int i = 0; fields[i]; i++) {
			cJSON *v = cJSON_GetObjectItem(q, fields[i]);
			if (v) cJSON_AddItemToObject(a, fields[i], cJSON_Duplicate(v, 1));
		}
		const char *e = upsert(a);
		cJSON_Delete(a);
		if (e) return reply_err(e);
		cJSON *r = reply_ok();
		cJSON_AddStringToObject(r, "id", id);
		return r;
	}
	if (!strcmp(op, "delete")) {
		const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(q, "id"));
		remove_ring_item(id);
		return del(id) ? reply_err("no such alarm") : reply_ok();
	}
	if (!strcmp(op, "stop")) { stop_ring("request"); return reply_ok(); }
	if (!strcmp(op, "list")) {
		cJSON *r = reply_ok(), *arr = cJSON_AddArrayToObject(r, "alarms"), *x;
		time_t now = time(NULL);
		cJSON_ArrayForEach(x, alarms) {
			cJSON *c = cJSON_Duplicate(x, 1);
			time_t nx = next_fire(x, now);
			char buf[32] = "";
			if (nx) strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", localtime(&nx));
			cJSON_AddStringToObject(c, "next", buf);
			cJSON_AddItemToArray(arr, c);
		}
		if (ring.fd >= 0) cJSON_AddStringToObject(r, "ringing", ring.id);
		return r;
	}
	return reply_err("unknown op");
}

/* ---------- the App's alarm object (stock alarmd ubus "alarm", over mina) ---------- */

static const char *const circles[] = { "ONCE", "EVERYDAY", "WORKDAY", "MONDAY_TO_FRIDAY", "HOLIDAY", "WEEKEND",
				       "WEEKLY", "MONTHLY", "YEARLY" };

static int circle_num(const char *c)
{
	for (int i = 0; c && i < 9; i++)
		if (!strcmp(c, circles[i])) return i;
	return 0;
}

static cJSON *ubus_reply(int code, cJSON *info)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "code", code);
	if (info) {
		char *s = cJSON_PrintUnformatted(info);
		cJSON_AddStringToObject(r, "info", s ? s : "{}");
		free(s);
		cJSON_Delete(info);
	}
	return r;
}

static int is_timer_type(const char *t) { return t && !strcasecmp(t, "timer"); }
static int is_alarm_type(const char *t) { return t && (!strcasecmp(t, "alarm") || !strcasecmp(t, "baby_course")); }

static void set_str(cJSON *a, const char *k, const char *v)
{
	if (cJSON_GetObjectItem(a, k)) cJSON_ReplaceItemInObject(a, k, cJSON_CreateString(v));
	else cJSON_AddStringToObject(a, k, v);
}

static void set_num(cJSON *a, const char *k, double v)
{
	if (cJSON_GetObjectItem(a, k)) cJSON_ReplaceItemInObject(a, k, cJSON_CreateNumber(v));
	else cJSON_AddNumberToObject(a, k, v);
}

/* the App's fields onto our alert object */
static void apply_fields(cJSON *a, cJSON *p)
{
	cJSON *v;
	if ((v = cJSON_GetObjectItem(p, "status")))
		set_str(a, "status", v->valueint ? "CLOSE" : "OPEN");
	if (cJSON_IsNumber(v = cJSON_GetObjectItem(p, "timestamp"))) {
		time_t t = (time_t)v->valuedouble;
		char dt[40];
		strftime(dt, sizeof dt, "%Y-%m-%dT%H:%M:%S", localtime(&t));
		set_str(a, "datetime", dt);
	}
	if (cJSON_IsNumber(v = cJSON_GetObjectItem(p, "circle")))
		set_str(a, "circle", v->valueint >= 0 && v->valueint < 9 ? circles[v->valueint] : "ONCE");
	if (cJSON_IsNumber(v = cJSON_GetObjectItem(p, "volume"))) set_num(a, "volume", v->valuedouble);
	static const char *const strs[] = { "event", "reminder", "extra", "behavior", "ringtone_query", "ringtone_type",
					    "ringtone_tab", "ringtone_name", "display_txt", "time_reminder", NULL };
	for (int i = 0; strs[i]; i++)
		if (cJSON_IsString(v = cJSON_GetObjectItem(p, strs[i]))) set_str(a, strs[i], v->valuestring);
	/* weekly days: the App's "extra" ("tue sat"; stock alarmd also knows "weekly:<days>"); our rule reads
	 * circle_extra */
	const char *ex = cJSON_GetStringValue(cJSON_GetObjectItem(a, "extra"));
	const char *circle = cJSON_GetStringValue(cJSON_GetObjectItem(a, "circle"));
	if (ex && *ex && circle && !strcmp(circle, "WEEKLY"))
		set_str(a, "circle_extra", strncmp(ex, "weekly:", 7) ? ex : ex + 7);
}

static cJSON *ubus_query(int timers)
{
	cJSON *info = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(info, timers ? "timer" : "alarm"), *x;
	time_t now = time(NULL);
	cJSON_ArrayForEach(x, alarms) {
		const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(x, "type"));
		if (is_timer_type(ty) != timers) continue;
		time_t t = next_fire(x, now);
		if (!t && parse_datetime(cJSON_GetStringValue(cJSON_GetObjectItem(x, "datetime")), &t)) t = 0;
		const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(x, "status"));
		cJSON *o = cJSON_CreateObject(), *v;
		cJSON_AddStringToObject(o, "id", cJSON_GetStringValue(cJSON_GetObjectItem(x, "id")) ?: "");
		cJSON_AddNumberToObject(o, "timestamp", (double)t);
		if (!timers) {
			cJSON_AddNumberToObject(o, "circle", circle_num(cJSON_GetStringValue(cJSON_GetObjectItem(x, "circle"))));
			cJSON_AddNumberToObject(o, "status", st && strcmp(st, "OPEN") ? 1 : 0);
		}
		v = cJSON_GetObjectItem(x, "volume");
		cJSON_AddNumberToObject(o, "volume", cJSON_IsNumber(v) ? v->valuedouble : 0);
		cJSON_AddStringToObject(o, "event", cJSON_GetStringValue(cJSON_GetObjectItem(x, "event")) ?: "");
		static const char *const opt[] = { "extra", "ringtone_query", "ringtone_type", "display_txt", "reminder",
						    "time_reminder", "ringtone_tab", "ringtone_name", NULL };
		for (int i = 0; !timers && opt[i]; i++) {
			const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(x, opt[i]));
			cJSON *tone = cJSON_GetObjectItem(x, "ringtone");
			if (!s && !strcmp(opt[i], "ringtone_type")) s = cJSON_GetStringValue(cJSON_GetObjectItem(tone, "type"));
			if (!s && !strcmp(opt[i], "ringtone_query"))
				s = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(tone, "request"), "query"));
			if (s && *s) cJSON_AddStringToObject(o, opt[i], s);
		}
		cJSON_AddItemToArray(arr, o);
	}
	if (timers && !cJSON_GetArraySize(arr)) { cJSON_Delete(info); return ubus_reply(1002, NULL); }
	return ubus_reply(0, info);
}

static void new_id(char out[37]);

static void new_id(char out[37])
{
	unsigned char r[16];
	FILE *f = fopen("/dev/urandom", "r");
	if (!f || fread(r, 1, sizeof r, f) != sizeof r)
		for (int i = 0; i < 16; i++) r[i] = (unsigned char)rand();
	if (f) fclose(f);
	r[6] = (r[6] & 0x0f) | 0x40;
	r[8] = (r[8] & 0x3f) | 0x80;
	snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2],
		 r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* ---------- list report to the speech cloud (stock alm_report_mibrain / tmr_report_mibrain, report.c) ---------- */

static struct { pid_t pid; long long due; } rep;

static void iso_time(time_t t, char out[40])
{
	struct tm tm;
	localtime_r(&t, &tm);
	long off = tm.tm_gmtoff / 60;
	size_t n = strftime(out, 40, "%Y-%m-%dT%H:%M:%S", &tm);
	snprintf(out + n, 40 - n, "%c%02ld:%02ld", off < 0 ? '-' : '+', labs(off) / 60, labs(off) % 60);
}

static char *report_body(int timers)
{
	char rid[37], dt[40];
	new_id(rid);
	cJSON *b = cJSON_CreateObject(), *x;
	char req[48];
	snprintf(req, sizeof req, "%s_%s", timers ? "TIMER" : "ALARM", rid);
	cJSON_AddStringToObject(b, "requestId", req);
	cJSON_AddStringToObject(b, "type", timers ? "TIMER" : "ALARM");
	cJSON *items = cJSON_AddArrayToObject(b, "alert_items");
	time_t now = time(NULL);
	cJSON_ArrayForEach(x, alarms) {
		const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(x, "type"));
		if (is_timer_type(ty) != timers) continue;
		const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(x, "status"));
		time_t t = next_fire(x, now);	/* the next ring for a repeating alarm, as stock updates expired ones */
		if (!t && parse_datetime(cJSON_GetStringValue(cJSON_GetObjectItem(x, "datetime")), &t)) continue;
		iso_time(t, dt);
		cJSON *o = cJSON_CreateObject(), *v = cJSON_GetObjectItem(x, "volume");
		cJSON_AddStringToObject(o, "id", cJSON_GetStringValue(cJSON_GetObjectItem(x, "id")) ?: "");
		cJSON_AddStringToObject(o, "type", timers ? "TIMER" : ty && !strcasecmp(ty, "reminder") ? "REMINDER" : "ALARM");
		cJSON_AddStringToObject(o, "circle", cJSON_GetStringValue(cJSON_GetObjectItem(x, "circle")) ?: "ONCE");
		cJSON_AddStringToObject(o, "status", st && strcmp(st, "OPEN") ? "OFF" : "ON");
		cJSON_AddNumberToObject(o, "volume", cJSON_IsNumber(v) ? v->valueint : 0);
		cJSON_AddStringToObject(o, "datetime", dt);
		cJSON_AddStringToObject(o, "event", cJSON_GetStringValue(cJSON_GetObjectItem(x, "event")) ?: "");
		if (!timers) {
			cJSON *tone = cJSON_GetObjectItem(x, "ringtone");
			const char *q = cJSON_GetStringValue(cJSON_GetObjectItem(x, "ringtone_query")) ?:
				cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(tone, "request"), "query"));
			const char *rt = cJSON_GetStringValue(cJSON_GetObjectItem(x, "ringtone_type")) ?:
				cJSON_GetStringValue(cJSON_GetObjectItem(tone, "type"));
			const char *ce = cJSON_GetStringValue(cJSON_GetObjectItem(x, "circle_extra"));
			cJSON_AddStringToObject(o, "reminder", cJSON_GetStringValue(cJSON_GetObjectItem(x, "reminder")) ?: "");
			if (q && *q) cJSON_AddStringToObject(o, "ringtone_query", q);
			if (rt && *rt) cJSON_AddStringToObject(o, "ringtone_type", rt);
			if (ce && *ce) cJSON_AddStringToObject(o, "circle_extra", ce);
		}
		cJSON_AddItemToArray(items, o);
	}
	char *s = cJSON_PrintUnformatted(b);
	cJSON_Delete(b);
	return s;
}

/* after every change (coalesced for a second) and once at start; a failure retries after 75 s (stock) */
static void report_tick(long long nm)
{
	int st;
	if (rep.pid > 0 && waitpid(rep.pid, &st, WNOHANG) == rep.pid) {
		rep.pid = 0;
		if (!WIFEXITED(st) || WEXITSTATUS(st)) { report_dirty = 1; rep.due = nm + 75000; }
	}
	if (!report_dirty || rep.pid > 0) return;
	if (!rep.due) rep.due = nm + 1000;
	if (nm < rep.due) return;
	struct config *cfg = config_load(assistant_conf);
	int on = !strcmp(config_get(cfg, "backend", "aivs"), "aivs") && config_int(cfg, "alarm.report", 1);
	config_free(cfg);
	if (!on) { report_dirty = 0; return; }
	if (time(NULL) < 1735689600) { rep.due = nm + 5000; return; }	/* no NTP yet: TLS would fail */
	char *ab = report_body(0), *tb = report_body(1);
	report_dirty = 0;
	rep.due = 0;
	pid_t parent = getpid();
	pid_t child = ab && tb ? fork() : -1;
	if (!child) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent) _exit(1);
		if (syscall(SYS_close_range, 3u, ~0u, 0))
			for (int fd = 3; fd < 1024; fd++) close(fd);
		int a = report_post(assistant_conf, "alarm", ab), t = report_post(assistant_conf, "timer", tb);
		_exit(a || t ? 1 : 0);
	}
	free(ab);
	free(tb);
	if (child < 0) { report_dirty = 1; rep.due = nm + 75000; }
	else rep.pid = child;
}

static cJSON *ubus_alarm(const char *m, cJSON *p)
{
	char *s = cJSON_PrintUnformatted(p);
	LOG("app %s %s", m, s ? s : "");
	free(s);
	if (!strncmp(m, "alarm_", 6)) m += 6;
	if (!strcmp(m, "get_volume")) {
		cJSON *info = cJSON_CreateObject();
		cJSON_AddNumberToObject(info, "volume", alarm_volume);
		return ubus_reply(0, info);
	}
	if (!strcmp(m, "set_volume")) return ubus_reply(set_volume(p) ? 1 : 0, NULL);
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(p, "type"));
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(p, "id"));
	if (!strcmp(m, "query")) {
		if (!type) return ubus_reply(1, NULL);
		if (!is_alarm_type(type) && !is_timer_type(type)) return ubus_reply(1005, NULL);
		return ubus_query(is_timer_type(type));
	}
	/* App edits may carry the same numeric switch returned by alarm_query. */
	const cJSON *status = cJSON_GetObjectItem(p, "status");
	if (status && (!strcmp(m, "create") || !strcmp(m, "modify")) &&
	    (!cJSON_IsNumber(status) || (status->valuedouble != 0 && status->valuedouble != 1)))
		return ubus_reply(1, NULL);
	if (!strcmp(m, "create")) {
		if (!type || !cJSON_IsNumber(cJSON_GetObjectItem(p, "timestamp"))) return ubus_reply(1, NULL);
		if (!is_alarm_type(type) && !is_timer_type(type)) return ubus_reply(1005, NULL);
		char nid[37];
		new_id(nid);
		cJSON *a = cJSON_CreateObject();
		cJSON_AddStringToObject(a, "id", nid);
		cJSON_AddStringToObject(a, "type", is_timer_type(type) ? "TIMER" : "ALARM");
		cJSON_AddStringToObject(a, "circle", "ONCE");
		cJSON_AddStringToObject(a, "source", "app");
		apply_fields(a, p);
		const char *e = upsert(a);
		cJSON_Delete(a);
		if (e) return ubus_reply(1, NULL);
		cJSON *info = cJSON_CreateObject();
		cJSON_AddStringToObject(cJSON_AddObjectToObject(info, "baby_course"), "id", nid);
		return ubus_reply(0, info);
	}
	if (!strcmp(m, "delete") || !strcmp(m, "close") || !strcmp(m, "open") || !strcmp(m, "modify")) {
		if (!type || !id) return ubus_reply(1, NULL);
		if (!is_alarm_type(type) && !is_timer_type(type)) return ubus_reply(1005, NULL);
		int i = find(id);
		if (i < 0) return ubus_reply(1004, NULL);
		if (!strcmp(m, "delete")) {
			int rc = del(id);
			if (!rc) remove_ring_item(id);
			return ubus_reply(rc ? 1 : 0, NULL);
		}
		cJSON *a = cJSON_Duplicate(cJSON_GetArrayItem(alarms, i), 1);
		if (!strcmp(m, "modify")) apply_fields(a, p);
		else set_str(a, "status", !strcmp(m, "open") ? "OPEN" : "CLOSE");
		/* reopening a rung one-shot alarm means its time on the next day it comes round */
		time_t t;
		const char *circle = cJSON_GetStringValue(cJSON_GetObjectItem(a, "circle"));
		int opening = !strcmp(m, "open") || (!strcmp(m, "modify") && status && !status->valueint);
		if (opening && (!circle || !strcmp(circle, "ONCE")) &&
		    !parse_datetime(cJSON_GetStringValue(cJSON_GetObjectItem(a, "datetime")), &t)) {
			time_t now = time(NULL);
			while (t <= now) t += 86400;
			char dt[40];
			strftime(dt, sizeof dt, "%Y-%m-%dT%H:%M:%S", localtime(&t));
			set_str(a, "datetime", dt);
		}
		const char *e = upsert(a);
		cJSON_Delete(a);
		if (!e && strcmp(m, "open")) remove_ring_item(id);
		return ubus_reply(e ? 1 : 0, NULL);
	}
	LOG("app alarm method %s not handled", m);
	return NULL;
}

/* ---------- lx06-miot bus: MIoT 6.1 alarm_stop ---------- */

static int bus = -1;
static long long bus_retry;

static void bus_send(cJSON *m)
{
	char *s = cJSON_PrintUnformatted(m);
	if (s && bus >= 0 && send(bus, s, strlen(s), MSG_NOSIGNAL) < 0) { close(bus); bus = -1; }
	free(s);
	cJSON_Delete(m);
}

/* local.alarm on the miot bus, for whoever subscribed there */
static void ring_event(int slot, int ringing)
{
	static const char *const kind[] = { "alarm", "alarm", "timer", "reminder" };
	const struct ring_item *item = &ring.items[slot];
	if (bus < 0) return;
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "method", "local.alarm");
	cJSON *p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(p, "id", item->id);
	cJSON_AddStringToObject(p, "kind", kind[item->kind & 3]);
	cJSON_AddBoolToObject(p, "ringing", ringing);
	cJSON_AddStringToObject(p, "text", item->reminder[0] ? item->reminder : item->event);
	bus_send(m);
}

static void bus_connect(void)
{
	bus_retry = now_ms() + 3000;
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", bus_path);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa)) { if (fd >= 0) close(fd); return; }
	bus = fd;
	cJSON *m = cJSON_CreateObject(), *p;
	cJSON_AddNumberToObject(m, "id", -1);
	cJSON_AddStringToObject(m, "method", "local.register");
	p = cJSON_AddObjectToObject(m, "params");
	cJSON_AddStringToObject(p, "name", "alarm");
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "siids"), cJSON_CreateNumber(6));
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "methods"), cJSON_CreateString("ubus.alarm.*"));
	bus_send(m);
}

static void bus_in(void)
{
	static char buf[65536];
	ssize_t n = recv(bus, buf, sizeof buf - 1, 0);
	if (n <= 0) { close(bus); bus = -1; return; }
	buf[n] = 0;
	cJSON *m = cJSON_Parse(buf);
	const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(m, "method"));
	cJSON *id = cJSON_GetObjectItem(m, "id"), *p = cJSON_GetObjectItem(m, "params");
	if (method && id) {
		cJSON *r = cJSON_CreateObject(), *res = NULL;
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 0));
		if (!strncmp(method, "ubus.alarm.", 11)) {
			res = ubus_alarm(method + 11, p);
		} else if (!strcmp(method, "action")) {
			int siid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "siid"));
			int aiid = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "aiid"));
			res = cJSON_CreateObject();
			if (siid == 6 && aiid == 1) { stop_ring("MIoT alarm_stop"); cJSON_AddNumberToObject(res, "code", 0); }
			else cJSON_AddNumberToObject(res, "code", -4003);
			cJSON_AddArrayToObject(res, "out");
		} else if (!strcmp(method, "get_properties") || !strcmp(method, "set_properties")) {
			cJSON *x;
			res = cJSON_CreateArray();
			cJSON_ArrayForEach(x, p) {
				cJSON *o = cJSON_CreateObject();
				cJSON_AddItemToObject(o, "did", cJSON_Duplicate(cJSON_GetObjectItem(x, "did"), 0));
				cJSON_AddItemToObject(o, "siid", cJSON_Duplicate(cJSON_GetObjectItem(x, "siid"), 0));
				cJSON_AddItemToObject(o, "piid", cJSON_Duplicate(cJSON_GetObjectItem(x, "piid"), 0));
				cJSON_AddNumberToObject(o, "code", -4003);
				cJSON_AddItemToArray(res, o);
			}
		}
		if (res) {
			cJSON_AddItemToObject(r, "result", res);
			bus_send(r);
		} else {
			cJSON *e = cJSON_AddObjectToObject(r, "error");
			cJSON_AddNumberToObject(e, "code", -32601);
			cJSON_AddStringToObject(e, "message", "method not supported");
			bus_send(r);
		}
	}
	cJSON_Delete(m);
}

/* ---------- audiod events: the wake word stops the alarm ---------- */

static int ev = -1;
static long long ev_retry;

static void ev_connect(void)
{
	ev_retry = now_ms() + 3000;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX, .sun_path = "/run/lx06-audiod/event" };
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa)) { if (fd >= 0) close(fd); return; }
	ev = fd;
}

static void ev_in(void)
{
	static char buf[4096];
	ssize_t n = read(ev, buf, sizeof buf - 1);
	if (n <= 0) { close(ev); ev = -1; return; }
	buf[n] = 0;
	for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n"))
		if (!strncmp(l, "wakeup", 6)) stop_ring("wake word");
}

/* ---------- main ---------- */

static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

int main(int argc, char **argv)
{
	const char *sock = "/run/lx06/alarm.sock";
	int o, use_syslog = 0;
	assistant_conf = access("/data/lx06/assistant.conf", R_OK) ? "/etc/lx06/assistant.conf" : "/data/lx06/assistant.conf";
	while ((o = getopt(argc, argv, "c:f:r:w:s:S:b:vL")) != -1) {
		switch (o) {
		case 'c': assistant_conf = optarg; break;
		case 'f': store_path = optarg; break;
		case 'r': sound_dir = optarg; break;
		case 'w': workday_path = optarg; break;
		case 's': sock = optarg; break;
		case 'S': sound_sock = optarg; break;
		case 'b': bus_path = optarg; break;
		case 'v': verbose = 1; break;
		case 'L': use_syslog = 1; break;
		default:
			fprintf(stderr, "usage: lx06-alarm [-c assistant.conf] [-f alarms.json] [-r sound dir] [-w workday.json] [-s socket] [-S sound socket] [-b miot socket] [-v] [-L]\n");
			return 2;
		}
	}
	if (use_syslog) {	/* stderr -> logger (busybox), like the other lx06 daemons */
		FILE *lg = popen("exec logger -t lx06-alarm", "w");
		if (lg) { dup2(fileno(lg), 2); setvbuf(stderr, NULL, _IOLBF, 0); }
	}
	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	load();
	mkdir("/run/lx06", 0755);
	unlink(sock);
	int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
	if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) || listen(lfd, 4)) {
		LOG("%s: %s", sock, strerror(errno));
		return 1;
	}
	chmod(sock, 0666);	/* client_allowed decides */
	LOG("ready, %d alarms", cJSON_GetArraySize(alarms));

	int cli[MAXCLI];
	for (int i = 0; i < MAXCLI; i++) cli[i] = -1;
	time_t last = time(NULL);
	while (!quit) {
		long long nm = now_ms();
		if (ring.fd < 0 && ring.queued_count) start_next_pending("next queued group");
		if (bus < 0 && nm >= bus_retry) bus_connect();
		if (ev < 0 && nm >= ev_retry) ev_connect();

		/* due alarms: collect every entry that should have fired in (last, now] before
		 * mutating the store. A clock jump forward >= 60 s only moves the window. */
		time_t now = time(NULL);
		if (now > last && now - last < 60) {
			cJSON *due[MAX_RING_ITEMS] = {0};
			const char *consumed_id[MAX_RING_ITEMS] = {0};
			time_t when[MAX_RING_ITEMS] = {0};
			int ndue = 0, changed = 0;
			for (int i = 0; i < cJSON_GetArraySize(alarms) && ndue < MAX_RING_ITEMS; i++) {
				cJSON *x = cJSON_GetArrayItem(alarms, i);
				time_t t = next_fire(x, last);
				if (!t || t > now) continue;
				due[ndue] = x;
				when[ndue++] = t;
			}
			for (int i = 1; i < ndue; i++) {
				cJSON *key = due[i];
				time_t kt = when[i];
				int j = i - 1;
				while (j >= 0 && (when[j] > kt || (when[j] == kt && strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(due[j], "id")) ?: "", cJSON_GetStringValue(cJSON_GetObjectItem(key, "id")) ?: "") > 0))) {
					due[j + 1] = due[j];
					when[j + 1] = when[j];
					j--;
				}
				due[j + 1] = key;
				when[j + 1] = kt;
			}
			for (int i = 0; i < ndue; i++) {
				cJSON *x = due[i];
				const char *circle = cJSON_GetStringValue(cJSON_GetObjectItem(x, "circle"));
				if (!circle || !strcmp(circle, "ONCE")) {
					cJSON_ReplaceItemInObject(x, "status", cJSON_CreateString("CLOSE"));
					const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(x, "type"));
					if (ty && !strcmp(ty, "TIMER")) consumed_id[i] = cJSON_GetStringValue(cJSON_GetObjectItem(x, "id"));
					changed = 1;
				}
			}
			if (ndue) {
				/* Merge only entries from the new batch. A later second never joins an
				 * already active group; it waits for the next rotation instead. */
				time_t group_sec = when[0];
				int new_group = ring.fd < 0;
				for (int i = 0; i < ndue; i++) {
					cJSON *snap = cJSON_Duplicate(due[i], 1);
					if (!snap) continue;
					if (ring.fd < 0) {
						start_ring(snap);
						cJSON_Delete(snap);
					} else if (new_group && when[i] == group_sec) {
						if (add_ring_item(snap) < 0) LOG("simultaneous ring group full");
						cJSON_Delete(snap);
					} else {
						queue_due_alarm(snap, when[i]);
					}
				}
				if (new_group && ring.fd >= 0 && ring.item_count > 1) {
					stop_resources();
					cJSON *primary = cJSON_GetArrayItem(alarms, find(ring.id));
					if (primary) start_resources(primary);
				}
				/* Remove only timers consumed in this scan; an earlier disabled timer is retained. */
				for (int i = 0; i < ndue; i++) {
					if (!consumed_id[i]) continue;
					int index = find(consumed_id[i]);
					if (index < 0) continue;
					cJSON *live = cJSON_GetArrayItem(alarms, index);
					const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(live, "status"));
					if (st && !strcmp(st, "CLOSE")) { cJSON_DeleteItemFromArray(alarms, index); changed = 1; }
				}
			}
			if (changed) save();
		}
		if (now != last) last = now;
		if (ring.fd >= 0 && ring.queued_count && nm - ring.group_started_ms >= 15000) {
			LOG("rotating to next queued alarm group");
			stop_ring("rotate");
			start_next_pending("rotate next");
		} else if (ring.fd >= 0 && nm >= ring.until) {
			stop_ring("timeout");
			start_next_pending("timeout next");
		}
		report_tick(nm);

		struct pollfd p[6 + MAXCLI];
		int n = 0, ip_bus = -1, ip_ev = -1, ip_ring = -1, ip_keys = -1;
		p[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
		if (bus >= 0) { ip_bus = n; p[n++] = (struct pollfd){ .fd = bus, .events = POLLIN }; }
		if (ev >= 0) { ip_ev = n; p[n++] = (struct pollfd){ .fd = ev, .events = POLLIN }; }
		int wait_pcm = ring.last_pcm && !ring.pending && nm - ring.last_pcm < 100;
		if (wait_pcm) p[n++] = (struct pollfd){ .fd = ring.resource, .events = POLLIN };
		if (ring.fd >= 0) { ip_ring = n; p[n++] = (struct pollfd){ .fd = ring.fd, .events = wait_pcm ? 0 : POLLOUT }; }
		if (ring.keys >= 0) { ip_keys = n; p[n++] = (struct pollfd){ .fd = ring.keys, .events = POLLIN }; }
		int base = n, slot[MAXCLI];
		for (int i = 0; i < MAXCLI; i++) if (cli[i] >= 0) {
			slot[n - base] = i;
			p[n++] = (struct pollfd){ .fd = cli[i], .events = POLLIN };
		}
		if (poll(p, (nfds_t)n, ring.fd >= 0 ? 100 : 500) < 0 && errno != EINTR) break;

		if (p[0].revents & POLLIN) {
			int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
			int i = 0;
			if (fd >= 0 && !client_allowed(fd)) { close(fd); fd = -1; }
			while (fd >= 0 && i < MAXCLI && cli[i] >= 0) i++;
			if (fd >= 0 && i < MAXCLI) cli[i] = fd;
			else if (fd >= 0) close(fd);
		}
		if (ip_bus >= 0 && p[ip_bus].revents) bus_in();
		if (ip_ev >= 0 && p[ip_ev].revents) ev_in();
		if (ip_keys >= 0 && p[ip_keys].revents) {
			struct input_event e[16];
			ssize_t r = read(ring.keys, e, sizeof e);
			for (ssize_t k = 0; k < r / (ssize_t)sizeof *e; k++)
				if (e[k].type == EV_KEY && e[k].value == 1) { stop_ring("key"); break; }
		}
		if (ip_ring >= 0 && ring.fd >= 0 && (p[ip_ring].revents & (POLLHUP | POLLERR))) {
			stop_ring("lx06-sound gone");
			start_next_pending("sound gone next");
		}
		else if (ip_ring >= 0 && ring.fd >= 0 && (wait_pcm || (p[ip_ring].revents & POLLOUT))) feed_ring();
		for (int k = base; k < n; k++) {
			if (!p[k].revents) continue;
			int i = slot[k - base];
			static char buf[65536];
			ssize_t r = recv(cli[i], buf, sizeof buf - 1, 0);
			if (r <= 0) { close(cli[i]); cli[i] = -1; continue; }
			buf[r] = 0;
			cJSON *q = cJSON_Parse(buf), *a = q ? request(q) : reply_err("bad json");
			char *s = cJSON_PrintUnformatted(a);
			if (s) send(cli[i], s, strlen(s), MSG_NOSIGNAL);
			free(s);
			cJSON_Delete(a);
			cJSON_Delete(q);
		}
	}
	stop_ring("exit");
	for (int i = 0; i < MAX_RING_ITEMS; i++) cJSON_Delete(ring.queued[i]);
	unlink(sock);
	return 0;
}
