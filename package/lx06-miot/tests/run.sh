#!/bin/sh
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-miot-tests
mkdir -p "$OUT"
if pkg-config --exists libcjson 2>/dev/null; then
	CJSON_CFLAGS=$(pkg-config --cflags libcjson)
	CJSON_LIBS=$(pkg-config --libs libcjson)
else
	CJSON_CFLAGS=
	CJSON_LIBS=-lcjson
fi
# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-Ipackage/lx06-miot/src -o "$OUT/test_devlist" package/lx06-miot/tests/test_devlist.c \
	package/lx06-miot/src/devlist.c $CJSON_LIBS
"$OUT/test_devlist"

# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -Ipackage/lx06-miot/src \
	-o "$OUT/test_keys" package/lx06-miot/tests/test_keys.c package/lx06-miot/src/keys.c
"$OUT/test_keys"

if pkg-config --exists alsa 2>/dev/null; then
	ALSA_CFLAGS=$(pkg-config --cflags alsa)
	ALSA_LIBS=$(pkg-config --libs alsa)
else
	ALSA_CFLAGS=
	ALSA_LIBS=-lasound
fi
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS $ALSA_CFLAGS \
	-Ipackage/lx06-miot/src -o "$OUT/test_device" package/lx06-miot/tests/test_device.c \
	package/lx06-miot/src/device.c package/lx06-assistant/src/config.c $CJSON_LIBS $ALSA_LIBS
"$OUT/test_device"

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS -Ipackage/lx06-miot/src \
	-o "$OUT/test_pending" package/lx06-miot/tests/test_pending.c $CJSON_LIBS
"$OUT/test_pending"

# Exercise the real local bus dispatcher, without starting radio, device or cloud sessions.
for test in test_local_scan test_local_control test_mina; do
	# test_mina includes mina.c and supplies an in-process HTTPS peer.
	transport="package/lx06-miot/src/mina.c package/lx06-miot/src/https.c"
	if [ "$test" = test_mina ]; then transport=; fi
	# shellcheck disable=SC2086
	"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS $ALSA_CFLAGS \
		-fsanitize=address,undefined -fno-omit-frame-pointer -Ipackage/lx06-assistant/src \
		-o "$OUT/$test" "package/lx06-miot/tests/$test.c" $transport \
		package/lx06-miot/src/cloud.c package/lx06-miot/src/device.c package/lx06-miot/src/devlist.c \
		package/lx06-miot/src/keys.c package/lx06-miot/src/minareg.c \
		package/lx06-assistant/src/config.c package/lx06-assistant/src/net.c \
		$CJSON_LIBS $ALSA_LIBS -lssl -lcrypto
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 "$OUT/$test"
done

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-fsanitize=address,undefined -fno-omit-frame-pointer -Ipackage/lx06-blegw/src \
	-o "$OUT/test_ble_lifecycle" package/lx06-miot/tests/test_ble_lifecycle.c $CJSON_LIBS -lcrypto
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 "$OUT/test_ble_lifecycle"

# lx06-oobe against the Mi Home side as reversed from the stock miio_client (tests/oobe_app.py)
if ! python3 -c 'import cryptography' 2>/dev/null; then
	echo "oobe: python3-cryptography missing, skipped"
	exit 0
fi
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $SAN $CJSON_CFLAGS -Ipackage/lx06-assistant/src \
	-Ipackage/lx06-blegw/src -o "$OUT/lx06-oobe" package/lx06-miot/src/oobe.c package/lx06-miot/src/ble_wifi.c \
	package/lx06-blegw/src/hci.c package/lx06-assistant/src/config.c $CJSON_LIBS -lcrypto
APP=package/lx06-miot/tests/oobe_app.py
PORT=$((20000 + $$ % 20000))
D=$OUT/oobe
rm -rf "$D"; mkdir -p "$D"
printf 'did = 123456789\nkey = 0123456789abcdef\ntoken = 00112233445566778899aabbccddeeff\n' > "$D/ot.id"
printf 'ot.identity = %s/ot.id\naivs.identity = %s/none\n' "$D" "$D" > "$D/miot.conf"
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $SAN $CJSON_CFLAGS -Ipackage/lx06-assistant/src \
	-Ipackage/lx06-blegw/src -o "$OUT/ble_peer" package/lx06-miot/tests/ble_peer.c \
	package/lx06-blegw/src/hci.c package/lx06-assistant/src/config.c $CJSON_LIBS -lcrypto
python3 package/lx06-miot/tests/ble_app.py "$OUT/ble_peer"

oobe() {	# args for lx06-oobe; then the app side: mode curve
	"$OUT/lx06-oobe" -c "$D/miot.conf" -i "" -p $PORT -t 20 -w "$D/wpa.conf" -b "$D/bind" -r "$D/rec.json" \
		$1 2> "$D/log" &
	pid=$!
	sleep 0.3
	tok=$(python3 "$APP" $PORT "$2" "${3:-3}") || { cat "$D/log"; echo "oobe: app side failed ($2)"; kill $pid; exit 1; }
	tok=$(echo "$tok" | tail -n 1)
}
check() { python3 -c "$1" "$D" || { cat "$D/log"; echo "oobe: check failed: $2"; exit 1; }; }

# made-up device, secure path, extents merged; only the record is written
oobe "-P" safe 3
wait $pid || { cat "$D/log"; echo "oobe: -P exit $?"; exit 1; }
[ "$tok" != 00112233445566778899aabbccddeeff ] || { echo "oobe: -P used the real token"; exit 1; }
[ ! -e "$D/wpa.conf" ] && [ ! -e "$D/bind" ] || { echo "oobe: -P touched the configuration"; exit 1; }
check 'import json,sys,os; d=sys.argv[1]; r=json.load(open(d+"/rec.json"))
assert r["ssid"]=="home \"net\" ü" and r["bind_key"]=="BK0123456789" and r["passwd_5g"]=="five-g-secret", r
assert os.stat(d+"/rec.json").st_mode & 0o777 == 0o600' "-P record"
grep -q 'BK0123456789\|pa"ss\|five-g' "$D/log" && { echo "oobe: secret in the log"; exit 1; }

# real identity, P-384, secure path: Wi-Fi configuration and pending bind
oobe "" safe 4
wait $pid || { cat "$D/log"; echo "oobe: safe exit $?"; exit 1; }
[ "$tok" = 00112233445566778899aabbccddeeff ] || { echo "oobe: wrong token in hello"; exit 1; }
check 'import json,sys,os; d=sys.argv[1]; w=open(d+"/wpa.conf").read(); b=json.load(open(d+"/bind"))
assert "ssid="+"home \"net\" ü".encode().hex()+"\n" in w and "psk=\"pa\"ss word 1\"" in w and "key_mgmt=WPA-PSK SAE" in w, w
assert b=={"bind_key":"BK0123456789","uid":1234567,"country_domain":"cn","tz":"Asia/Shanghai","gmt_offset":28800,"config_type":"app"}, b
assert all(os.stat(d+f).st_mode & 0o777 == 0o600 for f in ("/wpa.conf","/bind"))' "safe result"
rm -f "$D/wpa.conf" "$D/bind"

# legacy miIO.config_router
oobe "" legacy
wait $pid || { cat "$D/log"; echo "oobe: legacy exit $?"; exit 1; }
check 'import json,sys; d=sys.argv[1]; assert json.load(open(d+"/bind"))["uid"]==1234567' "legacy result"
rm -f "$D/wpa.conf" "$D/bind"

# a forged sign is refused and nothing is written
oobe "" badsign
kill $pid; wait $pid && { echo "oobe: badsign accepted"; exit 1; }
[ ! -e "$D/wpa.conf" ] && [ ! -e "$D/bind" ] || { echo "oobe: badsign wrote the configuration"; exit 1; }
grep -q 'sign invalid' "$D/log" || { cat "$D/log"; echo "oobe: badsign not reported"; exit 1; }
if grep -q 'ERROR: AddressSanitizer\|runtime error' "$D/log"; then cat "$D/log"; exit 1; fi
echo "oobe: 4 provisioning scenarios passed"

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-fsanitize=address,undefined -fno-omit-frame-pointer -Ipackage/lx06-miot/src -Ipackage/lx06-assistant/src \
	-o "$OUT/test_minareg" package/lx06-miot/tests/test_minareg.c package/lx06-miot/src/minareg.c \
	package/lx06-miot/src/https.c package/lx06-assistant/src/config.c package/lx06-assistant/src/net.c \
	$CJSON_LIBS -lssl -lcrypto
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 "$OUT/test_minareg"
