/* The alarm and timer lists to the speech cloud, as the stock alarmd (alm_report_mibrain / tmr_report_mibrain):
 * POST {"requestId":"ALARM_<uuid>","type":"ALARM","alert_items":[...]} to https://api.ai.xiaomi.com/aivs/event/v3/
 * alarms with the device's AIVS authorization. The cloud answers "我有几个闹钟" from this list and turns "删掉明天
 * 的闹钟" into Alerts.DeleteAlert with our ids. Runs in a disposable child; HTTP 200 is success (stock). */
#include "report.h"
#include "backend.h"
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>

static size_t sink(char *data, size_t size, size_t count, void *ctx)
{
	char *buf = ctx;
	size_t have = strlen(buf), n = size * count, room = 255 - have;
	memcpy(buf + have, data, n < room ? n : room);
	buf[have + (n < room ? n : room)] = 0;
	return n;
}

int report_post(const char *config, const char *what, const char *body)
{
	struct config *cfg = config_load(config);
	char auth[1100] = "Authorization: ", resp[256] = "";
	int rc = -1;
	if (aivs_authorization_cfg(cfg, auth + 15, sizeof auth - 15)) {
		fprintf(stderr, "alarm: %s report: no AIVS credentials\n", what);
		config_free(cfg);
		return -1;
	}
	CURL *c = curl_easy_init();
	struct curl_slist *h = curl_slist_append(NULL, auth);
	h = curl_slist_append(h, "Content-Type: application/json");
	memset(auth, 0, sizeof auth);
	if (c && h) {
		curl_easy_setopt(c, CURLOPT_URL, config_get(cfg, "alarm.report_url", "https://api.ai.xiaomi.com/aivs/event/v3/alarms"));
		curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
		curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sink);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, resp);
		CURLcode e = curl_easy_perform(c);
		long code = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		resp[strcspn(resp, "\r\n")] = 0;
		if (e) fprintf(stderr, "alarm: %s report: %s\n", what, curl_easy_strerror(e));
		else fprintf(stderr, "alarm: %s report: HTTP %ld %.120s\n", what, code, resp);
		rc = !e && code == 200 ? 0 : -1;
	}
	curl_slist_free_all(h);
	if (c) curl_easy_cleanup(c);
	config_free(cfg);
	return rc;
}
