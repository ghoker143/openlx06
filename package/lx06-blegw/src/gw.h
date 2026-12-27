/* lx06-blegw gateway mode (gw.c) */
#pragma once

struct gw_opts {
	int hci;
	const char *bus;	/* lx06-miot's socket */
	const char *keys;	/* cached _sync.ble_mesh_ctl_info result */
	const char *devices;	/* cached devices and product rules */
	const char *beacons;	/* cached MiBeacon devices (beacon keys) */
};

int gw_run(const struct gw_opts *o);
