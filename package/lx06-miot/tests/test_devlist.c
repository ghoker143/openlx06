#include <stdio.h>
#include <string.h>
#include "../src/devlist.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static const char *sample =
	"{\"devices\":["
	"{\"did\":\"mesh-1\",\"pdid\":21606,\"type\":\"mesh\",\"online\":true,\"rssi\":-40,\"name\":\"Light\"},"
	"{\"did\":\"mesh-2\",\"pdid\":21606,\"type\":\"mesh\",\"online\":false,\"rssi\":-70,\"name\":\"Switch\"},"
	"{\"did\":\"beacon-1\",\"pdid\":12505,\"type\":\"beacon\",\"online\":true,\"rssi\":-52,\"name\":\"Scale\"}"
	"]}";

static int test_all_and_filters(void)
{
	cJSON *doc = cJSON_Parse(sample), *devs = cJSON_GetObjectItem(doc, "devices");
	CHECK(devs != NULL);
	cJSON *all = devlist_all(devs, "speaker-1", "xiaomi.wifispeaker.lx06", 1);
	CHECK(cJSON_GetArraySize(all) == 4);
	cJSON *sp = cJSON_GetArrayItem(all, 0);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(sp, "did")), "speaker-1"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(sp, "type")), "speaker"));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(all, 1), "total")) == 4);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(all, 1), "name")), "Light"));
	cJSON_Delete(all);

	cJSON *params = cJSON_Parse("{\"type\":\"mesh\"}");
	cJSON *subs = devlist_subdev_list(devs, params);
	CHECK(cJSON_GetArraySize(subs) == 2);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(subs, 0), "did")), "mesh-1"));
	cJSON_Delete(subs);
	cJSON_Delete(params);

	params = cJSON_Parse("{\"offset\":1,\"limit\":1}");
	cJSON *page = devlist_sub_devices(devs, params);
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(page, "sub_devices")) == 1);
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(page, "has_more")));
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(page, "next_offset")) == 2);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(page, "total")) == 3);
	cJSON_Delete(page);
	cJSON_Delete(params);
	cJSON_Delete(doc);
	return 0;
}

static int test_check_subdev_list(void)
{
	cJSON *doc = cJSON_Parse(sample), *devs = cJSON_GetObjectItem(doc, "devices");
	cJSON *id = cJSON_CreateNumber(42);
	cJSON *params = cJSON_Parse("{\"type\":\"mesh\",\"devices\":[\"mesh-1\",\"mesh-2\",\"beacon-1\",\"missing\"]}");
	cJSON *r = devlist_check(devs, id, params);
	CHECK(r != NULL);
	CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(r, "id")) == 42);
	cJSON *one = cJSON_GetObjectItem(r, "mesh-1");
	CHECK(one && !cJSON_GetObjectItem(one, "online") && cJSON_GetNumberValue(cJSON_GetObjectItem(one, "rssi")) == -40);
	cJSON *two = cJSON_GetObjectItem(r, "mesh-2");
	CHECK(two && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(two, "online")), "false"));
	CHECK(!cJSON_GetObjectItem(r, "beacon-1"));
	cJSON *unk = cJSON_GetObjectItem(r, "unkown_list");
	CHECK(cJSON_GetArraySize(unk) == 2);
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(unk, 0)), "beacon-1"));
	CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(unk, 1)), "missing"));
	cJSON_Delete(r);
	cJSON_Delete(params);

	params = cJSON_Parse("{\"type\":\"mesh\",\"devices\":[1,2,3,4,5,6,7,8,9,10,11]}");
	CHECK(devlist_check(devs, id, params) == NULL);
	cJSON_Delete(params);
	params = cJSON_Parse("{\"type\":\"other\",\"devices\":[]}");
	CHECK(devlist_check(devs, id, params) == NULL);
	cJSON_Delete(params);
	cJSON_Delete(id);
	cJSON_Delete(doc);
	return 0;
}

int main(void)
{
	if (test_all_and_filters() || test_check_subdev_list()) return 1;
	puts("2 devlist tests passed");
	return 0;
}
