/* Test transport: a local seqpacket socket replaces CID 4. No radio, cloud or network changes. */
#define _GNU_SOURCE
#define main oobe_main
#include "../src/oobe.c"
#undef main
#include "../src/ble_wifi.c"

int main(int argc, char **argv)
{
	if (argc != 5) return 1;
	struct ble_wifi *b = calloc(1, sizeof *b);
	b->peer = atoi(argv[1]);
	b->listener = -1;
	FILE *f = fopen(argv[2], "r");
	if (!f) return 2;
	b->pub = PEM_read_PUBKEY(f, NULL, NULL, NULL);
	fclose(f);
	g.wifi_conf = argv[3];
	g.bind_file = argv[4];
	struct pollfd p = {b->peer, POLLIN, 0};
	int rc = 1;
	while (poll(&p, 1, 3000) > 0 && b->peer >= 0) {
		cJSON *cfg = ble_wifi_read(b, p.revents);
		if (!cfg) continue;
		rc = apply(cfg, "BLE");
		cJSON_Delete(cfg);
		ble_wifi_result(b, rc ? 1 : 0, 123456789);
		break;
	}
	ble_wifi_close(b);
	return rc;
}
