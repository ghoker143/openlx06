/* Wi-Fi power save of an interface, through nl80211. Needs CAP_NET_ADMIN. 0, or a negative errno.
 * Turning it off returns once the access point knows that we listen all the time, some tens of ms later. */
int power_save(const char *iface, int on);
