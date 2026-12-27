#!/bin/sh
# Needs the ENet sources: the download directory has them after `make enet-source` or a full build.
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-nearest-tests
mkdir -p "$OUT/enet"
[ -f "$OUT/enet/host.c" ] || {
	for f in dl/enet/enet-*.tar.gz; do
		[ -f "$f" ] || { echo "ENet sources missing: run make enet-source"; exit 1; }
		tar xzf "$f" -C "$OUT/enet" --strip-components=1
	done
}
E=$OUT/enet
DEFS="-DHAS_SOCKLEN_T -DHAS_POLL -DHAS_FCNTL -DHAS_MSGHDR_FLAGS -DHAS_INET_PTON -DHAS_INET_NTOP"
SRC="$E/callbacks.c $E/compress.c $E/host.c $E/list.c $E/packet.c $E/peer.c $E/protocol.c $E/unix.c"
# shellcheck disable=SC2086
"$CC" -O1 -w -shared -fPIC $DEFS -I"$E/include" -o "$OUT/libenet.so" $SRC
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -DAWAKE_MS=700 ${CFLAGS:-} -I"$E/include" \
	-o "$OUT/lx06-nearest" package/lx06-nearest/src/nearest.c package/lx06-nearest/tests/powersave_stub.c -L"$OUT" -Wl,-rpath,"$OUT" -lenet
# the real one at least compiles
"$CC" -std=gnu11 -Wall -Wextra -Werror -c -o "$OUT/powersave.o" package/lx06-nearest/src/powersave.c
export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
python3 package/lx06-nearest/tests/nearest_test.py "$OUT/lx06-nearest" "$OUT/libenet.so"
