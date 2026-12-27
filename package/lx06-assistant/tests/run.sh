#!/bin/sh
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-assistant-tests
mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -Ipackage/lx06-assistant/src \
	-o "$OUT/test_mp3" package/lx06-assistant/tests/test_mp3.c package/lx06-assistant/src/play.c -lmpg123 -lpthread
"$OUT/test_mp3" "$OUT/mp3-$$.sock"

"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -shared -fPIC -o "$OUT/media_player.so" \
	package/lx06-assistant/src/media_player.c -lmpg123 -lcurl -lpthread
python3 package/lx06-assistant/tests/media_test.py "$OUT/media_player.so"

export OUT
sh package/lx06-assistant/tests/build.sh
export LX06_SOUND="$OUT/lx06-sound" ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
python3 package/lx06-assistant/tests/assistant_bus_test.py "$OUT/lx06-assistant" &
bus=$!
rc=0
python3 package/lx06-assistant/tests/turn_test.py "$OUT/lx06-assistant" || rc=1
wait $bus || rc=1
[ $rc = 0 ] || exit 1
