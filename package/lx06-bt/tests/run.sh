#!/bin/sh
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-bt-tests
mkdir -p "$OUT"
if pkg-config --exists libcjson 2>/dev/null; then
	CJSON_CFLAGS=$(pkg-config --cflags libcjson)
	CJSON_LIBS=$(pkg-config --libs libcjson)
else
	CJSON_CFLAGS=
	CJSON_LIBS=-lcjson
fi
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-Ipackage/lx06-assistant/src \
	-o "$OUT/test_bt" package/lx06-bt/tests/test_bt.c \
	package/lx06-bt/src/mgmt.c package/lx06-bt/src/sdp.c package/lx06-bt/src/avdtp.c package/lx06-bt/src/avrcp.c package/lx06-bt/src/a2dp.c \
	package/lx06-bt/src/keys.c package/lx06-assistant/src/config.c $CJSON_LIBS -lsbc -lfdk-aac
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 "$OUT/test_bt"
