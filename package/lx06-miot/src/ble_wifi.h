#pragma once
#include <cjson/cJSON.h>
#include <poll.h>
#include <stdint.h>

struct ble_wifi;
struct ble_wifi *ble_wifi_open(const char *pubkey, const char *sn);
void ble_wifi_close(struct ble_wifi *b);
int ble_wifi_fd(struct ble_wifi *b);
/* Returns a validated router request for the existing OOBE apply path. */
cJSON *ble_wifi_read(struct ble_wifi *b, short events);
void ble_wifi_result(struct ble_wifi *b, int code, uint64_t did);
