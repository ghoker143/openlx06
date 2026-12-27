#pragma once
/* mina device identity for a new owner (stock miio_helper STATE_BIND_UID_TO_MICO →
 * matool_identify_and_bind_device <uid> → messagingagent identify_device + registerDevice, BindAPI::bind). */
#include <stddef.h>

struct config;

/* transport: returns the HTTP status and a malloc'd body, or -1 */
struct minareg_io {
	int (*request)(void *ctx, const char *method, const char *url, const char *body, char **resp);
	void *ctx;
};

/* what the registration reports about the speaker */
struct minareg_dev {
	const char *sn, *mac, *did, *bssid;
};

/* Generates a device ID and channel secret, registers them (register_device), binds them to uid (/bind/),
 * picks the broker from the broker list and writes the identity file (cfg mina.identity, 0600).
 * io NULL = HTTPS. 0 on success. */
int minareg_run(const struct config *cfg, const char *uid, const struct minareg_dev *dev, const struct minareg_io *io);

/* Read-only DeviceAPI query. Positive owner UID, 0 for unbound, -1 for a failed lookup. */
long long mina_super_admin(const struct config *cfg, const char *devid, const char *secret, long long owner);

/* What the owner calls devices and where they are: dids "a,b,.." -> [{"did","name","room"}] (those that are not in
 * the home are left out), NULL on failure. */
struct cJSON;
struct cJSON *mina_places(const struct config *cfg, const char *devid, const char *secret, long long owner,
			  const char *dids);

/* the parts, exposed for tests */
void minareg_uuid(char out[37]);
void minareg_secret(char out[45]);
unsigned minareg_hash(const char *uuid);
int minareg_pick_broker(const char *list, const char *devid, char *host, size_t hn, int *port);
/* [04][IV 16][RSA-OAEP-SHA1(secret)][len-prefixed AES-128-CBC(secret[0..16], IV, plain)][HMAC-SHA1(secret, all before)] */
unsigned char *minareg_seal(const char *server_key_file, const char *secret, const unsigned char *plain, size_t n,
			    const unsigned char iv[16], size_t *out_len);
/* base64(HMAC-SHA256(secret[0..16], devid "/" sn "/" nonce)) */
char *minareg_sign(const char *secret, const char *devid, const char *sn, const char *nonce);
/* base64({"deviceID":..., "hmac": base64(HMAC-SHA1(secret[0..16], devid))}) */
char *minareg_bind_payload(const char *devid, const char *secret);
char *minareg_b64(const unsigned char *d, size_t n);
