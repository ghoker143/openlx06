#!/bin/sh
# Changes to the target directory that no Buildroot option makes.
#   vendor/         keys of Xiaomi's servers, taken from the factory firmware (not in the repository)
#   local/overlay/  secrets of one speaker, such as /etc/wpa_supplicant.conf and /root/.ssh/authorized_keys
set -e
TARGET=$1
TOP=$(cd "$(dirname "$0")/../.." && pwd)

# The drivers probe before the rootfs is mounted: their firmware is built into the kernel (external.mk)
rm -rf "$TARGET/lib/firmware"

# No program here uses these, and Buildroot has no option for them: the C++ and OpenMP libraries of the toolchain, parts
# of libnl, alsa-lib, mpg123 (we have our own players) and curl, and every CA certificate once more in its own file
# next to ca-certificates.crt.
for lib in libstdc++ libgomp libgcc_s libnl-route-3 libnl-nf-3 libnl-xfrm-3 libnl-idiag-3 libatopology libout123 libsyn123; do
	rm -f "$TARGET/lib/$lib.so"* "$TARGET/usr/lib/$lib.so"*
done
for program in mpg123 mpg123-id3dump mpg123-strip out123 wcurl; do
	rm -f "$TARGET/usr/bin/$program"
done
rm -rf "$TARGET/usr/lib/mpg123" "$TARGET/usr/share/ca-certificates"
find "$TARGET/etc/ssl/certs" -type l -delete

# A program that needs a library removed above would only fail on the speaker
find "$TARGET" -type f \( -name '*.so*' -o -perm -100 \) -exec "$HOST_DIR/bin/aarch64-linux-readelf" -d {} + 2>/dev/null |
	sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u | while read -r lib; do
	[ -e "$TARGET/lib/$lib" ] || [ -e "$TARGET/usr/lib/$lib" ] ||
		{ echo "post-build: a program needs $lib, which is not in the target" >&2; exit 1; }
done

for key in ble-oobe-public.pem mina-server.pem; do
	rm -f "$TARGET/etc/lx06/$key"
	[ ! -r "$TOP/vendor/$key" ] || install -D -m 0644 "$TOP/vendor/$key" "$TARGET/etc/lx06/$key"
done

# The sample configuration joins any open network
rm -f "$TARGET/etc/wpa_supplicant.conf"
if [ -d "$TOP/local/overlay" ]; then
	cp -a "$TOP/local/overlay/." "$TARGET/"
	[ ! -d "$TARGET/root/.ssh" ] || chmod -R go-rwx "$TARGET/root/.ssh"
	[ ! -f "$TARGET/etc/wpa_supplicant.conf" ] || chmod 600 "$TARGET/etc/wpa_supplicant.conf"
else
	echo 'post-build: no local/overlay, the image has no Wi-Fi credentials and SSH keys'
fi
