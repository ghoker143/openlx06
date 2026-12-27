#pragma once
#include <cjson/cJSON.h>
#include <string.h>

/* The miot policy check and audiod executor must interpret the same value. */
static inline int json_bool(const cJSON *v, int *out)
{
	if (cJSON_IsBool(v)) { *out = cJSON_IsTrue(v); return 0; }
	if (cJSON_IsNumber(v) && (v->valuedouble == 0 || v->valuedouble == 1)) { *out = v->valueint; return 0; }
	if (cJSON_IsString(v)) {
		if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) { *out = 1; return 0; }
		if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) { *out = 0; return 0; }
	}
	return -1;
}

static inline int param_bool(const cJSON *p, int *out)
{
	if (cJSON_IsArray(p)) p = cJSON_GetArrayItem(p, 0);
	else if (cJSON_IsObject(p)) p = cJSON_GetObjectItem(p, "value");
	return json_bool(p, out);
}

static inline int action_bool(const cJSON *p, int *out)
{
	const cJSON *v = cJSON_GetObjectItem(p, "in");
	if (cJSON_IsArray(v)) {
		v = cJSON_GetArrayItem(v, 0);
		if (cJSON_IsObject(v)) {
			const cJSON *piid = cJSON_GetObjectItem(v, "piid");
			if (piid && (!cJSON_IsNumber(piid) || piid->valuedouble != 1)) return -1;
			v = cJSON_GetObjectItem(v, "value");
		}
	}
	if (!v) v = cJSON_GetObjectItem(p, "value");
	return json_bool(v, out);
}
