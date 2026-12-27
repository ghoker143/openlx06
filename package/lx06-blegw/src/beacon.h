/* MiBeacon gateway for lx06-blegw: Bluetooth sensors, locks, scales of the account, bridged to the cloud as
 * the stock mibt_mesh_rtl plugin does. */
#pragma once
#include <cjson/cJSON.h>
#include <stdint.h>

struct hci_adv;

/* what beacon.c needs from the gateway (gw.c) */
int gw_online(void);
void gw_call(const char *method, cJSON *params, int uptype, void (*cb)(cJSON *result, cJSON *error, intptr_t arg),
	     intptr_t arg);
void gw_send(cJSON *m);	/* an upload (method, params, ...); taken over; the answer is logged */
void gw_report(cJSON *m);	/* the same for subscribers on the speaker only, never the cloud; taken over */
void gw_call_logged(const char *method, cJSON *params, int uptype);
void gw_log_reply(const char *method, cJSON *result, cJSON *error);

void beacon_init(const char *cache);
void beacon_on_adv(void *ctx, const struct hci_adv *a);
/* keepalive, authorization refresh; call about once a second */
void beacon_tick(void);
/* append known devices to a JSON array for lx06-miot's device list */
void beacon_device_list(cJSON *arr);
void beacon_catalog(cJSON *arr);
/* Caller owns the returned value. NULL means no fresh authorized sample. */
cJSON *beacon_property(const char *did, int siid, int piid);
