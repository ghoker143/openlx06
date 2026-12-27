/* Device list management responses, independent of the cloud transport for testability. */
#pragma once
#include <cjson/cJSON.h>

/* all known devices: speaker + Mesh/MiBeacon subdevices; caller owns the returned value */
cJSON *devlist_all(const cJSON *subdevices, const char *speaker_did, const char *speaker_model, int speaker_online);
cJSON *devlist_subdev_list(const cJSON *subdevices, const cJSON *params);
cJSON *devlist_sub_devices(const cJSON *subdevices, const cJSON *params);
/* original miIO.check_subdev_list response; NULL means invalid request */
cJSON *devlist_check(const cJSON *subdevices, const cJSON *id, const cJSON *params);
