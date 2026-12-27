#!/bin/sh
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-alarm-tests
mkdir -p "$OUT"
# shellcheck disable=SC2086
COMMON=package/lx06-assistant/src
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -I"$COMMON" \
	-o "$OUT/lx06-alarm" \
	package/lx06-alarm/src/alarm.c package/lx06-alarm/src/resource.c package/lx06-alarm/src/report.c \
	"$COMMON/config.c" "$COMMON/aivs.c" "$COMMON/wyoming.c" "$COMMON/openai.c" "$COMMON/net.c" "$COMMON/ws.c" \
	"$COMMON/oggopus.c" \
	-lcjson -lopus -lmpg123 -lcurl -lssl -lcrypto -lpthread -lm
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} \
	-o "$OUT/lx06-sound" package/lx06-sound/src/sound.c \
	-lcjson -lspeexdsp -lasound -lm
# independent (own temp directory and ports), mostly waiting for alarms to come due
python3 package/lx06-alarm/tests/alarm_test.py "$OUT/lx06-alarm" "$OUT/lx06-sound" &
alarm=$!
rc=0
python3 package/lx06-alarm/tests/resource_test.py "$OUT/lx06-alarm" || rc=1
wait $alarm || rc=1
exit $rc
