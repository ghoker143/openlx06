#include "devlist.h"
#include <stdio.h>
#include <string.h>

static const cJSON *sub_find(const cJSON *subdevices, const char *did)
{
	const cJSON *x;
	cJSON_ArrayForEach(x, subdevices) {
		const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(x, "did"));
		if (d && !strcmp(d, did)) return x;
	}
	return NULL;
}

static cJSON *sub_device_json(const cJSON *x, int num, int total)
{
	cJSON *o = cJSON_Duplicate(x, 1);
	if (!o) o = cJSON_CreateObject();
	if (!cJSON_GetObjectItem(o, "did")) cJSON_AddStringToObject(o, "did", "");
	cJSON_AddNumberToObject(o, "num", num);
	cJSON_AddNumberToObject(o, "total", total);
	if (!cJSON_GetObjectItem(o, "online")) cJSON_AddBoolToObject(o, "online", 0);
	if (!cJSON_GetObjectItem(o, "name")) {
		const cJSON *p = cJSON_GetObjectItem(o, "pdid");
		if (cJSON_IsNumber(p)) {
			char b[32];
			snprintf(b, sizeof b, "pdid.%d", (int)p->valuedouble);
			cJSON_AddStringToObject(o, "name", b);
		} else {
			cJSON_AddStringToObject(o, "name", "");
		}
	}
	return o;
}

cJSON *devlist_all(const cJSON *subdevices, const char *speaker_did, const char *speaker_model, int speaker_online)
{
	int n = cJSON_GetArraySize(subdevices) + 1, num = 0;
	cJSON *arr = cJSON_CreateArray();
	cJSON *sp = cJSON_CreateObject();
	cJSON_AddStringToObject(sp, "did", speaker_did ? speaker_did : "");
	cJSON_AddStringToObject(sp, "type", "speaker");
	cJSON_AddStringToObject(sp, "model", speaker_model ? speaker_model : "");
	cJSON_AddStringToObject(sp, "name", speaker_model ? speaker_model : "");
	cJSON_AddBoolToObject(sp, "online", speaker_online != 0);
	cJSON_AddNumberToObject(sp, "num", ++num);
	cJSON_AddNumberToObject(sp, "total", n);
	cJSON_AddItemToArray(arr, sp);
	const cJSON *x;
	cJSON_ArrayForEach(x, subdevices)
		cJSON_AddItemToArray(arr, sub_device_json(x, ++num, n));
	return arr;
}

cJSON *devlist_subdev_list(const cJSON *subdevices, const cJSON *params)
{
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(params, "type"));
	cJSON *arr = cJSON_CreateArray();
	int total = cJSON_GetArraySize(subdevices), num = 0;
	const cJSON *x;
	cJSON_ArrayForEach(x, subdevices) {
		const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(x, "type"));
		if (type && *type && (!t || strcmp(t, type))) continue;
		cJSON_AddItemToArray(arr, sub_device_json(x, ++num, total));
	}
	return arr;
}

cJSON *devlist_sub_devices(const cJSON *subdevices, const cJSON *params)
{
	int offset = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "offset"));
	int limit = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(params, "limit"));
	if (offset < 0) offset = 0;
	if (limit <= 0) limit = 50;
	if (limit > 200) limit = 200;
	int total = cJSON_GetArraySize(subdevices);
	cJSON *r = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(r, "sub_devices");
	for (int i = offset; i < total && i < offset + limit; i++)
		cJSON_AddItemToArray(arr, sub_device_json(cJSON_GetArrayItem(subdevices, i), i + 1, total));
	int got = cJSON_GetArraySize(arr);
	cJSON_AddNumberToObject(r, "total", total);
	cJSON_AddBoolToObject(r, "has_more", offset + got < total);
	cJSON_AddNumberToObject(r, "next_offset", offset + got);
	return r;
}

cJSON *devlist_check(const cJSON *subdevices, const cJSON *id, const cJSON *params)
{
	const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(params, "type"));
	const cJSON *devs = cJSON_GetObjectItem(params, "devices");
	if (!devs || !cJSON_IsArray(devs) || cJSON_GetArraySize(devs) > 10 || (type && strcmp(type, "mesh")))
		return NULL;
	cJSON *r = cJSON_CreateObject(), *unknown = cJSON_AddArrayToObject(r, "unkown_list");
	if (cJSON_IsNumber(id)) cJSON_AddNumberToObject(r, "id", id->valuedouble);
	const cJSON *x;
	cJSON_ArrayForEach(x, devs) {
		const char *did = cJSON_GetStringValue(x);
		const cJSON *s = did ? sub_find(subdevices, did) : NULL;
		const char *st = s ? cJSON_GetStringValue(cJSON_GetObjectItem(s, "type")) : NULL;
		if (!s || !st || strcmp(st, "mesh")) {
			if (did) cJSON_AddItemToArray(unknown, cJSON_CreateString(did));
			continue;
		}
		cJSON *o = cJSON_AddObjectToObject(r, did);
		int online = cJSON_IsTrue(cJSON_GetObjectItem(s, "online"));
		if (!online) cJSON_AddStringToObject(o, "online", "false");
		const cJSON *rssi = cJSON_GetObjectItem(s, "rssi");
		cJSON_AddNumberToObject(o, "rssi", cJSON_IsNumber(rssi) ? rssi->valuedouble : 0);
	}
	return r;
}
