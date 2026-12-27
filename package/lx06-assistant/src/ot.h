/* Device-cloud client: renews the aivs token (ot.c). */
#pragma once
struct config;

/* one session: log in to the device cloud, fetch a token, store it; 0 on success */
int ot_renew(const struct config *cfg);
/* seconds until the stored token should be renewed (0: now) */
long ot_renew_in(const struct config *cfg);
