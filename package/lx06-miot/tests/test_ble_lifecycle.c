#define _GNU_SOURCE
#include "../src/ble_wifi.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)

static int advertised;
struct hci *hci_open(int dev) { (void)dev; return NULL; }
void hci_close(struct hci *h) { (void)h; }
int hci_advertise_stop(struct hci *h) { (void)h; return 0; }
int hci_peripheral(struct hci *h, const uint8_t *ad, size_t n, const uint8_t *rsp, size_t nr)
{
	(void)h; (void)ad; (void)n; (void)rsp; (void)nr;
	advertised++;
	return 0;
}

static void packet(struct ble_wifi *b, int peer, const uint8_t *p, size_t n,
		   const uint8_t *want, size_t nwant)
{
	CHECK(send(peer, p, n, 0) == (ssize_t)n);
	CHECK(!ble_wifi_read(b, POLLIN));
	uint8_t reply[64];
	CHECK(recv(peer, reply, sizeof reply, MSG_DONTWAIT) == (ssize_t)nwant);
	CHECK(!memcmp(reply, want, nwant));
}

int main(void)
{
	int fds[2];
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
	struct ble_wifi b = { .peer = fds[0], .listener = -1, .radio = (struct hci *)1,
		.ready = 1, .applying = 1, .notify = (1u << 5) | (1u << 20) };
	b.last = uptime() - 61;
	CHECK(!ble_wifi_read(&b, 0) && b.peer == fds[0]); /* router/cloud wait can exceed 60 s */
	packet(&b, fds[1], (uint8_t[]){2,0,2}, 3, (uint8_t[]){3,23,0}, 3);
	packet(&b, fds[1], (uint8_t[]){0x12,18,0,0,1}, 5, (uint8_t[]){1,0x12,18,0,14}, 5);
	packet(&b, fds[1], (uint8_t[]){0x12,3,0,0}, 4, (uint8_t[]){1,0x12,3,0,14}, 5);
	memset(b.key, 0xaa, sizeof b.key);
	memset(b.data, 0xbb, sizeof b.data);
	close(fds[1]);
	CHECK(!ble_wifi_read(&b, POLLHUP));
	CHECK(b.peer == -1 && !b.ready && !b.notify && advertised == 1);
	CHECK(!memcmp(b.key, (uint8_t[32]){0}, 32) && !memcmp(b.data, (uint8_t[MAX_DATA]){0}, MAX_DATA));
	ble_wifi_result(&b, 1, 0); /* phone has gone; no stale success or second configuration */
	CHECK(!b.applying);
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
	b.peer = fds[0];
	b.last = uptime() - 61;
	CHECK(!ble_wifi_read(&b, 0) && b.peer == -1 && advertised == 2);
	close(fds[1]);
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds));
	b.peer = fds[0];
	b.last = uptime();
	uint8_t oversized[24] = {0x12,18,0};
	CHECK(send(fds[1], oversized, sizeof oversized, 0) == sizeof oversized);
	CHECK(!ble_wifi_read(&b, POLLIN) && b.peer == -1 && advertised == 3);
	close(fds[1]);
	puts("BLE lifecycle: applying, busy, disconnect, cleanup, idle and oversized PDU passed");
	return 0;
}
